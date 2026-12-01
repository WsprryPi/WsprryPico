#pragma once

#include "rf/amplifier_enable.hpp"
#include "rf/filter_selector.hpp"
#include "rf/indicator_gate.hpp"
#include "rf/stream_engine.hpp"

namespace wsprrypico::rf {

enum class DriverEventKind { Alarm, DmaComplete, DmaError };
enum class LaunchResult { Launched, Rescheduled, Rejected };
struct DriverEvent {
    DriverEventKind kind;
    std::uint64_t epoch;
    std::uint64_t sequence = 0;
};

// Same-core IRQ/foreground boundary. No methods allocate on the execution path.
class PioDmaHardware {
  public:
    using Handler = void (*)(void*, DriverEvent);
    virtual ~PioDmaHardware() = default;
    // Owner-core SDK verification, called once per new execution epoch.
    virtual execution::PadObservation verify_pad() {
        return {};
    }
    virtual std::uint32_t lock() = 0;
    virtual void unlock(std::uint32_t saved) = 0;
    virtual bool open(Handler handler, void* context) = 0;
    // Immediate RF clamp, before any fallible DMA cleanup wait.
    virtual void force_inactive() = 0;
    virtual bool halt(std::uint64_t deadline_ns) = 0;
    virtual bool dma(const std::uint32_t* data, std::uint32_t words, bool increment,
                     std::uint64_t epoch, std::uint64_t sequence) = 0;
    virtual bool alarm(std::uint64_t start_ns, std::uint64_t epoch) = 0;
    // Exact wakeup, without the prelaunch advance used by alarm().
    virtual bool retry_alarm(std::uint64_t when_ns, std::uint64_t epoch) = 0;
    // Waits only inside the short prelaunch window; deadline is exclusive.
    virtual LaunchResult launch(std::uint64_t start_ns, std::uint64_t deadline_ns,
                                LaunchEnable enable = {}) = 0;
    [[nodiscard]] virtual std::uint64_t launch_observed_ns() const = 0;
    [[nodiscard]] virtual std::uint64_t now_ns() const = 0;
    [[nodiscard]] virtual bool stalled() const = 0;
    [[nodiscard]] virtual bool active() const = 0;
    virtual bool inhibited() const {
        return false;
    }
    virtual bool rf_inactive_verified() const {
        return !active();
    }
};

class PioDmaSink final : public BlockSink {
  public:
    explicit PioDmaSink(PioDmaHardware& hardware, IndicatorGate* indicator = nullptr,
                        AmplifierEnable* amplifier = nullptr, FilterSelector* filters = nullptr)
        : hw_(hardware), indicator_(indicator), amplifier_(amplifier), filters_(filters) {}
    PioDmaSink(const PioDmaSink&) = delete;
    PioDmaSink& operator=(const PioDmaSink&) = delete;
    std::uint64_t amplifier_lead_ns() const override {
        return amplifier_ && amplifier_->enabled() ? amplifier_->timing().lead_ns() : 0;
    }
    std::uint64_t amplifier_tail_ns() const override {
        return amplifier_ && amplifier_->enabled() ? amplifier_->timing().tail_ns() : 0;
    }
    [[nodiscard]] std::string_view diagnostic() const override {
        return failure_;
    }
    execution::PadObservation pad_observation() const override {
        return pad_;
    }
    bool stop(std::uint64_t deadline_ns) override;
    bool submit(std::uint64_t epoch, std::uint64_t sequence, std::span<const std::uint32_t> words,
                std::uint64_t samples) override;
    [[nodiscard]] bool schedules_locally() const override {
        return true;
    }
    [[nodiscard]] std::uint64_t start_resolution_ns() const override {
        return 1000;
    }
    bool arm(std::uint64_t epoch, std::uint64_t start_ns, std::uint64_t total_samples,
             LaunchGuard guard = {}) override;
    SinkReport poll(std::uint64_t now_ns) override;
    AmplifierObservation timing_observation() {
        Guard lock(hw_);
        return observation_;
    }
    bool execution_started() const override {
        return launch_ns_.has_value();
    }
    [[nodiscard]] bool output_active() const override {
        return hw_.active() || (amplifier_ && amplifier_->output_active_or_unknown()) ||
               (filters_ && filters_->output_active_or_unknown());
    }

  private:
    struct Guard {
        PioDmaHardware& hw;
        std::uint32_t saved;
        explicit Guard(PioDmaHardware& h) : hw(h), saved(h.lock()) {}
        ~Guard() {
            hw.unlock(saved);
        }
    };
    struct Block {
        std::span<const std::uint32_t> words;
        std::uint64_t samples = 0;
        std::uint64_t sequence = 0;
    };
    static void dispatch(void* context, DriverEvent event);
    void event(DriverEvent event);
    bool queue_tail();
    bool halt_output(std::uint64_t deadline_ns);
    void complete_rf();
    bool expander_boot() const { return filters_ && filters_->uses_expander(); }
    void service_expander();
    SinkReport report_locked();
    void normal_expander_cleanup(std::uint64_t now);
    std::optional<std::uint64_t> cleanup_deadline_;
    bool finish_expander(std::uint64_t until);
    void finish_tail();
    void fault(const char* reason);
    PioDmaHardware& hw_;
    IndicatorGate* indicator_;
    AmplifierEnable* amplifier_;
    FilterSelector* filters_;
    std::array<Block, 2> queue_{};
    std::size_t head_ = 0, queued_ = 0;
    bool opened_ = false, tail_ = false, tail_submitted_ = false;
    execution::EngineState state_ = execution::EngineState::Idle;
    LaunchGuard guard_{};
    execution::PadObservation pad_;
    std::uint64_t epoch_ = 0, submitted_ = 0, accepted_ = 0;
    std::uint64_t dma_blocks_ = 0, dma_samples_ = 0, total_ = 0, start_ = 0;
    std::uint32_t zero_ = 0;
    std::optional<std::uint64_t> launch_ns_ = {};
    std::optional<std::uint64_t> enable_ns_, tail_deadline_ns_;
    std::optional<std::uint64_t> break_ns_, selected_ns_;
    bool filters_ready_ = false;
    AmplifierObservation observation_;
    const char* failure_ = "";
};

} // namespace wsprrypico::rf
