#pragma once
#include "rf/amplifier_timing.hpp"
#include "rf/reference_measurement.hpp"
#include "rf/refill_metrics.hpp"
#include "rf/si5351_engine.hpp"
#include "time/utc_discipline.hpp"

#include <atomic>

namespace wsprrypico::rf {
// Single producer/single consumer rendezvous. There is no abandoned command:
// caller-owned payloads remain immutable and alive until a matching completion.
// Failure to acknowledge invokes the platform's non-returning recovery hook.
class WorkerEngine final : public execution::RfEngine {
  public:
    using Now = std::uint64_t (*)();
    using Wait = void (*)();
    using Failure = void (*)();
    using Mask = std::uint32_t (*)();
    using Restore = void (*)(std::uint32_t);
    WorkerEngine(execution::RfEngine& engine, time::UtcDiscipline& clock, Now now, Wait wait,
                 Failure failure, Mask mask, Restore restore);
    // Worker owner only; call continuously, including with no commands.
    void step();
    std::size_t preparation_memory_bytes(const execution::Job& job) const override {
        return engine_.preparation_memory_bytes(job);
    }
    execution::PadObservation pad_observation() const override {
        call(Op::Inspect);
        return pad_reply_;
    }
    execution::SynthesisObservation synthesis_observation() const override {
        // Immutable ARM evidence is copied with each ordinary RPC reply.
        // Reading it adds no extra rendezvous to a timing-sensitive launch.
        return synthesis_reply_;
    }
    execution::PrepareResult prepare(const execution::Job&) override;
    bool set_frequency_correction_ppb(std::int32_t) override;
    bool schedules_locally() const override {
        return true;
    }
    std::uint64_t filter_preparation_ns() const override {
        return engine_.filter_preparation_ns();
    }
    std::uint64_t amplifier_lead_ns() const override {
        return engine_.amplifier_lead_ns();
    }
    std::uint64_t amplifier_tail_ns() const override {
        return engine_.amplifier_tail_ns();
    }
    bool owns_execution_plan() const override {
        return owns_execution_plan_;
    }
    std::uint64_t start_resolution_ns() const override {
        return 1000;
    }
    std::uint64_t completion_acknowledgement_ns() const override {
        return completion_acknowledgement_ns_;
    }
    bool externally_controlled_completion() const override {
        return externally_controlled_completion_;
    }
    bool schedule(const execution::Job&, std::uint64_t, const execution::LocalStartConditions&) override;
    bool begin(const execution::Job&, std::uint64_t) override {
        return false;
    }
    execution::EngineReport poll(std::uint64_t) override;
    execution::EngineReport observe(std::uint64_t) override { call(Op::Observe); return report_; }
    bool disable(std::uint64_t) override;
    void inhibit_output() override {
        safety_inhibited_.store(true, std::memory_order_release);
    }
    bool output_active() const override;
    bool execution_started() const override;
    std::string_view diagnostic() const override {
        return diagnostic_;
    }
    struct Metrics {
        AmplifierObservation amplifier;
        std::optional<si5351::Engine::Observation> si5351;
        std::optional<ReferenceMeasurement> reference;
        std::string_view reference_error;
        // Start-to-start gap already includes preceding poll and command/probe work.
        std::uint64_t commands = 0, max_service_gap_ns = 0, max_poll_ns = 0;
        std::uint64_t max_roundtrip_ns = 0;
        std::uint64_t probes = 0, max_probe_ns = 0;
        std::uint64_t safety_requested_ns = 0, safety_stopped_ns = 0;
        std::uint64_t safety_input_requested_us = 0, safety_input_duration_us = 0;
        bool safety_input_reset = false, safety_input_fault = false;
        std::uint64_t dma_irqs = 0, max_irq_ns = 0, launch_ns = 0;
        std::uint64_t launch_epoch = 0, launch_target_ns = 0;
        std::uint64_t alarm_irqs = 0, max_alarm_irq_ns = 0, tail_irqs = 0, dma_errors = 0;
        RefillMetrics::Snapshot refill;
        std::size_t stack_used_bytes = 0;
        std::uint32_t stack_guard_bottom = 0, stack_guard_limit = 0;
        std::uint32_t stack_fault_status = 0;
        bool stack_guard_valid = false;
    };
    // Refresh live observations without running the diagnostic probe.
    Metrics observations();
    Metrics metrics();
    // Core 0 requests; callbacks execute only on the RF owner. A successful
    // suspend must be paired with resume after the SDK's flash safe zone exits.
    bool suspend_background(std::uint64_t deadline_ns);
    void resume_background();
    void set_background_control(bool (*pause)(std::uint64_t, void*), void (*resume)(void*),
                                void* context) {
        background_pause_ = pause;
        background_resume_ = resume;
        background_context_ = context;
    }
    void set_probe(void (*probe)(Metrics&, void*), void* context) {
        probe_ = probe;
        probe_context_ = context;
    }
    // Fixed-cost state copy only: no bus access, stack scan, allocation or wait.
    // Unlike the diagnostic probe, it may run during a timing-sensitive job.
    void set_observer(void (*observer)(Metrics&, void*), void* context) {
        observer_ = observer;
        observer_context_ = context;
    }
    // Configure before starting the worker. The probe observes input only;
    // physical disable remains on the engine-owning worker, never in an ISR.
    void bind_selector(ExpanderSelector* selector) { selector_ = selector; }
    void set_safety(bool (*probe)(void*), void* context) {
        safety_probe_ = probe;
        safety_context_ = context;
    }
    [[nodiscard]] bool safety_inhibited() const {
        return safety_inhibited_.load(std::memory_order_acquire);
    }
    [[nodiscard]] const std::atomic<bool>& safety_latch() const {
        return safety_inhibited_;
    }
    // Non-returning platform recovery only. No RPC, reset or admission release.
    void latch_output_inhibit() {
        safety_inhibited_.store(true, std::memory_order_release);
    }

  private:
    enum class Op { Observe, Inspect, Observations, Metrics, Prepare, Schedule, Disable, Correct, Suspend, Resume };
    void call(Op) const;
    void check_safety();
    execution::RfEngine& engine_;
    ExpanderSelector* selector_ = nullptr;
    time::UtcDiscipline& clock_;
    mutable time::UtcDiscipline staged_clock_;
    time::UtcDiscipline worker_clock_;
    Now now_;
    Wait wait_;
    Failure failure_;
    Mask mask_;
    Restore restore_;
    const std::uint64_t completion_acknowledgement_ns_;
    const bool externally_controlled_completion_;
    const bool owns_execution_plan_;
    // 0: producer owns payload, 1: consumer owns it, 2: completed.
    mutable std::atomic<unsigned> phase_{0};
    mutable Op op_ = Op::Inspect;
    const execution::Job* job_ = nullptr;
    std::uint64_t instant_ = 0;
    std::int32_t correction_ = 0;
    execution::LocalStartConditions conditions_{};
    execution::PrepareResult prepared_;
    execution::EngineReport report_{};
    mutable execution::PadObservation pad_reply_{};
    mutable execution::SynthesisObservation synthesis_reply_{};
    bool result_ = false;
    mutable std::string_view diagnostic_;
    void (*probe_)(Metrics&, void*) = nullptr;
    void* probe_context_ = nullptr;
    void (*observer_)(Metrics&, void*) = nullptr;
    void* observer_context_ = nullptr;
    execution::EngineState worker_state_ = execution::EngineState::Idle;
    std::uint64_t last_step_ = 0;
    Metrics worker_metrics_{}, reply_metrics_{};
    bool (*safety_probe_)(void*) = nullptr;
    void* safety_context_ = nullptr;
    std::atomic<bool> safety_inhibited_{false};
    bool safety_stopped_ = false;
    bool background_suspended_ = false;
    bool (*background_pause_)(std::uint64_t, void*) = nullptr;
    void (*background_resume_)(void*) = nullptr;
    void* background_context_ = nullptr;
    mutable std::uint64_t max_roundtrip_ = 0;
};
static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
} // namespace wsprrypico::rf
