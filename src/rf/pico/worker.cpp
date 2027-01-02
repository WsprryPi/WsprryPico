#include "rf/pico/worker.hpp"

#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/si5351_qualification.hpp"
#include "hardware/structs/watchdog.h"
#ifdef WSPRRY_PICO_GP14_RUNTIME_BUTTON
#include "provisioning/button_safety.hpp"
#endif
#include "hardware/sync.h"
#include "pico/flash.h"
#include "pico/multicore.h"
#include "pico/time.h"
#include "rf/pico/pico_pio_dma.hpp"
#include "rf/pico/si5351_platform.hpp"
#include "runtime/pico/stack_guard.h"
#include "time/capture_gap.hpp"

#include <algorithm>
#include <memory>

extern "C" int __real_flash_safe_execute(void (*)(void*), void*, std::uint32_t);

namespace wsprrypico::rf {
namespace {
alignas(8) std::uint32_t worker_stack[4096];
WorkerEngine* worker = nullptr;
std::atomic<unsigned> ready{0};
std::optional<unsigned> emergency_rf, emergency_amplifier, emergency_gate;
bool emergency_gate_high = true;
bool emergency_amplifier_high = true;
std::array<std::pair<unsigned, bool>, hardware::FilterSettings::maximum_outputs>
    emergency_filters{};
unsigned emergency_filter_count = 0;
std::uint64_t now() {
    return time_us_64() * 1000ULL;
}
void wait() {
    tight_loop_contents();
}
[[noreturn]] void failure() {
    // A missing RF-core acknowledgement cannot use another mailbox command.
    // Latch admission first, then override the immutable validated boot pins.
    // The amplifier override persists across a late worker SIO write. Retain
    // fault/ownership and let the watchdog enter inhibited recovery.
    if (worker)
        worker->latch_output_inhibit();
    if (emergency_rf) {
        gpio_set_outover(*emergency_rf, GPIO_OVERRIDE_LOW);
        // Final launch changes OUTOVER, never OEOVER. Keep an emergency
        // clamp effective even if another core resumes between instructions.
        gpio_set_oeover(*emergency_rf, GPIO_OVERRIDE_LOW);
    }
    if (emergency_gate)
        gpio_set_outover(*emergency_gate,
                         emergency_gate_high ? GPIO_OVERRIDE_LOW : GPIO_OVERRIDE_HIGH);
    if (emergency_amplifier)
        gpio_set_outover(*emergency_amplifier,
                         emergency_amplifier_high ? GPIO_OVERRIDE_LOW : GPIO_OVERRIDE_HIGH);
    for (unsigned i = 0; i < emergency_filter_count; ++i)
        gpio_set_outover(emergency_filters[i].first,
                         emergency_filters[i].second ? GPIO_OVERRIDE_LOW : GPIO_OVERRIDE_HIGH);
    watchdog_hw->scratch[2] = 0x52464331; // RFC1: missing RF-core acknowledgement.
    while (true)
        tight_loop_contents(); // Existing watchdog enters inhibited recovery.
}
void run() {
    if (!wsprry_stack_guard_snapshot().valid)
        failure();
    if (!flash_safe_execute_core_init())
        failure();
    ready.store(1, std::memory_order_release);
    while (true)
        worker->step();
}
} // namespace
namespace {
PicoPioDma* drive_hardware = nullptr;
PioDmaSink* direct_sink = nullptr;
si5351::BootResult clock_boot;
si5351::Engine* si_engine = nullptr;
si5351::PicoExecutionPlatform* si_platform = nullptr;
} // namespace
const si5351::BootResult& clock_boot_result() {
    return clock_boot;
}
int gpio_drive_observation() {
    return drive_hardware ? drive_hardware->drive_observation() : -1;
}
FeedbackHandoff* feedback_handoff() {
    return si_platform ? &si_platform->handoff : nullptr;
}
std::uint32_t feedback_epoch() {
    return si_platform ? si_platform->feedback_epoch() : 0;
}
time::gps::CycleSnapshot reference_count_at_pps() {
    return si_platform ? si_platform->pps_snapshot() : time::gps::CycleSnapshot{};
}
WorkerEngine& start_worker(time::UtcDiscipline& clock, const hardware::PinPlan& pins,
                           bool storage_healthy, IndicatorGate& indicator, unsigned drive_ma,
                           AmplifierEnable* amplifier, FilterSelector* filters,
                           const std::optional<hardware::Si5351Settings>& settings,
                           bool gps_pps_calibration) {
    if (!hardware::operational(pins))
        failure();
    execution::RfEngine* selected = nullptr;
    const bool selector_boot = storage_healthy && filters && filters->uses_expander();
    const bool ptt_safe = !amplifier || !amplifier->output_active_or_unknown();
    auto initialize_selector = [&](bool rf_off) {
        const auto pair = filters->settings().i2c->pair;
        if (pair < hardware::i2c_pairs.size())
            filters->initialize_expander(pico_i2c_controller(hardware::i2c_pairs[pair]), rf_off,
                                         ptt_safe, I2cController::deadline(now(), 5'000'000));
    };
    if (pins.engine == hardware::PinPlan::Engine::Direct) {
        static PicoPioDma direct_hardware(*pins.rf, drive_ma);
        if (selector_boot) {
            direct_hardware.force_inactive();
            initialize_selector(direct_hardware.rf_inactive_verified());
        }
        static PioDmaSink sink(direct_hardware, &indicator, amplifier, filters);
        // The complete direct waveform buffers are large. Allocate them only
        // for the immutable direct boot plan; reserving their BSS for a Si5351
        // boot would consume the heap needed by native job preparation.
        static const auto direct_engine = std::make_unique<StreamEngine>(sink, filters);
        drive_hardware = &direct_hardware;
        direct_sink = &sink;
        selected = direct_engine.get();
    } else {
        if (!settings ||
            !hardware::validate_si5351(pins, *settings, 0,
                                       filters ? filters->settings() : hardware::FilterSettings{})
                 .valid())
            failure();
        static si5351::PicoBus bus;
        static si5351::Device device(bus);
        static si5351::PicoExecutionPlatform platform(
            pins, *settings, filters ? filters->settings() : hardware::FilterSettings{}, bus,
            device, gps_pps_calibration);
        if (storage_healthy && platform.initialize_gate()) {
            clock_boot = si5351::prepare_boot(
                bus, device,
                [&](std::uint64_t until) {
                    return bus.attach_at_boot(*pins.i2c_pair, settings->address, until);
                },
                now, [](std::uint64_t next) { busy_wait_until(from_us_since_boot(next / 1000)); });
        }
        if (selector_boot)
            initialize_selector(clock_boot.verified);
        static si5351::Engine engine(
            settings->synthesis, device, platform, WSPRRY_PICO_SI5351_ENGINEERING, &indicator,
            amplifier, filters,
            hardware::si5351_ordinary_supported(pins, *settings, clock_get_hz(clk_sys),
                                                filters ? filters->settings()
                                                        : hardware::FilterSettings{}));
        if (!clock_boot.verified)
            engine.inhibit_output();
        si_engine = &engine;
        si_platform = &platform;
        selected = &engine;
        if (storage_healthy) {
            emergency_gate = settings->gate;
            emergency_gate_high = settings->gate_active_high;
        }
    }
    static WorkerEngine proxy(*selected, clock, now, wait, failure, save_and_disable_interrupts,
                              restore_interrupts);
    proxy.bind_selector(filters ? filters->expander() : nullptr);
    if (si_engine)
        proxy.set_background_control(
            [](std::uint64_t deadline, void* context) {
                return static_cast<si5351::Engine*>(context)->suspend_background(deadline);
            },
            [](void* context) { static_cast<si5351::Engine*>(context)->resume_background(); },
            si_engine);
    if (worker)
        failure();
    if (storage_healthy) {
        emergency_rf = pins.rf;
        emergency_amplifier = pins.amplifier;
        emergency_amplifier_high = pins.amplifier_active_high;
        if (filters) {
            emergency_filter_count = filters->settings().output_count;
            for (unsigned i = 0; i < emergency_filter_count; ++i) {
                const auto& output = filters->settings().outputs[i];
                emergency_filters[i] = {output.gp, output.active_high};
            }
        }
    }
    static const bool boot_safe = storage_healthy &&
                                  (!amplifier || !amplifier->output_active_or_unknown()) &&
                                  (!filters || !filters->output_active_or_unknown());
#ifdef WSPRRY_PICO_GP14_RUNTIME_BUTTON
    static const auto button = pins.button;
    if (button) {
        gpio_init(*button);
        gpio_set_dir(*button, GPIO_IN);
        gpio_pull_up(*button);
    }
    static provisioning::ButtonSafety safety;
    proxy.set_safety(
        [](void* context) {
            return !boot_safe || static_cast<provisioning::ButtonSafety*>(context)->observe(
                                     time_us_64(), button && !gpio_get(*button));
        },
        &safety);
#else
    proxy.set_safety([](void*) { return !boot_safe; }, nullptr);
#endif
    if (drive_hardware)
        drive_hardware->set_output_inhibit(proxy.safety_latch());
    std::fill(std::begin(worker_stack), std::end(worker_stack), 0xa59c37e1U);
    proxy.set_observer(
        [](WorkerEngine::Metrics& result, void*) {
            if (si_engine && si_platform) {
                result.si5351 = si_engine->observation();
                result.amplifier = result.si5351->amplifier;
                result.reference = si_platform->reference();
                result.reference_error = si_platform->reference_diagnostic();
            } else if (direct_sink)
                result.amplifier = direct_sink->timing_observation();
        },
        nullptr);
    proxy.set_probe(
        [](WorkerEngine::Metrics& result, void* context) {
#ifdef WSPRRY_PICO_GP14_RUNTIME_BUTTON
            result.safety_input_requested_us = safety.requested_at_us();
            result.safety_input_duration_us = safety.duration_us();
            result.safety_input_reset = safety.reset();
            result.safety_input_fault = safety.fault();
#endif
            (void)context;
            if (drive_hardware) {
                const auto driver = drive_hardware->metrics();
                result.dma_irqs = driver.dma_irqs;
                result.max_irq_ns = driver.max_irq_ns;
                result.launch_ns = driver.launch_ns;
                result.launch_epoch = driver.launch_epoch;
                result.launch_target_ns = driver.launch_target_ns;
                result.alarm_irqs = driver.alarm_irqs;
                result.max_alarm_irq_ns = driver.max_alarm_irq_ns;
                result.tail_irqs = driver.tail_irqs;
                result.dma_errors = driver.dma_errors;
                result.refill = driver.refill;
            }
            std::size_t free = 0;
            // Keep the 16-bit counter serviced even during explicit diagnostics.
            // Check every sentinel and retain the independent hardware guard.
            while (free < std::size(worker_stack)) {
                if (si_platform)
                    si_platform->poll_active_counter();
                const auto end = std::min(free + 256, std::size(worker_stack));
                while (free < end && worker_stack[free] == 0xa59c37e1U)
                    ++free;
                if (free != end)
                    break;
            }
            result.stack_used_bytes = sizeof(worker_stack) - free * sizeof(worker_stack[0]);
            const auto guard = wsprry_stack_guard_snapshot();
            result.stack_guard_bottom = guard.bottom;
            result.stack_guard_limit = guard.limit;
            result.stack_fault_status = guard.fault_status;
            result.stack_guard_valid =
                guard.valid && guard.bottom == reinterpret_cast<std::uintptr_t>(worker_stack);
        },
        nullptr);
    worker = &proxy;
    multicore_launch_core1_with_stack(run, worker_stack, sizeof(worker_stack));
    const auto started = now();
    while (!ready.load(std::memory_order_acquire)) {
        if (now() - started >= 100'000'000ULL)
            failure();
        wait();
    }
    return proxy;
}
int guarded_flash_execute(void (*operation)(void*), void* context, std::uint32_t timeout_ms) {
    // SDK lockout can interrupt an in-flight idle reference I2C transfer. Pause
    // and acknowledge it on its owner before asking the SDK to halt that core.
    // Early startup has no worker; the SDK retains its normal safety checks.
    static bool active = false; // Core 0 only; reject nested flash callbacks.
    if (get_core_num() != 0 || active)
        return PICO_ERROR_NOT_PERMITTED;
    time::CaptureGap capture_gap;
    active = true;
    if (worker && !worker->suspend_background(now() + 100'000'000ULL)) {
        active = false;
        return PICO_ERROR_NOT_PERMITTED;
    }
    const auto result = __real_flash_safe_execute(operation, context, timeout_ms);
    if (worker)
        worker->resume_background();
    active = false;
    return result;
}
} // namespace wsprrypico::rf

extern "C" int __wrap_flash_safe_execute(void (*operation)(void*), void* context,
                                         std::uint32_t timeout_ms) {
    return wsprrypico::rf::guarded_flash_execute(operation, context, timeout_ms);
}
