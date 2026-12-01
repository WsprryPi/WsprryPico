#pragma once

#include "rf/waveform.hpp"

namespace wsprrypico::rf {
class FilterSelector;

struct LaunchTarget {
    bool admissible = false;
    std::uint64_t monotonic_ns = 0;
};

struct LaunchGuard {
    LaunchTarget (*project)(void*) = nullptr;
    void* context = nullptr;
    std::uint64_t deadline_ns = 0; // Exclusive; zero retains strict relative bench launch.
    std::uint64_t cleanup_timeout_ns = 100'000'000;
    [[nodiscard]] LaunchTarget target(std::uint64_t fallback) const {
        return project ? project(context) : LaunchTarget{true, fallback};
    }
};

struct SinkReport {
    execution::EngineState state = execution::EngineState::Idle;
    std::uint64_t epoch = 0;
    std::uint64_t completed_blocks = 0;
    std::uint64_t consumed_samples = 0;
    // IRQ-driven sinks sample time together with state after acquiring their lock.
    std::optional<std::uint64_t> observed_monotonic_ns = {};
    std::optional<bool> observed_output_active = {};
    std::optional<std::uint64_t> launch_monotonic_ns = {};
    execution::ChainPhase chain_phase = execution::ChainPhase::Unspecified;
    std::optional<std::uint64_t> tail_deadline_monotonic_ns = {};
    int filter_selector = -1;
    std::optional<execution::ExpanderObservation> expander = {};
};

// stop() must release all submitted spans
// synchronously on success. The owner must successfully disable before destroying
// either engine or sink. Calls are serialized, not concurrent/ISR-safe. Progress is ordered,
// epoch-bound and monotonic.
class BlockSink {
  public:
    virtual ~BlockSink() = default;
    virtual execution::PadObservation pad_observation() const {
        return {};
    }
    virtual std::uint64_t amplifier_lead_ns() const {
        return 0;
    }
    virtual std::uint64_t amplifier_tail_ns() const {
        return 0;
    }
    [[nodiscard]] virtual std::string_view diagnostic() const {
        return {};
    }
    virtual bool stop(std::uint64_t deadline_ns) = 0;
    virtual bool submit(std::uint64_t epoch, std::uint64_t sequence,
                        std::span<const std::uint32_t> words, std::uint64_t valid_samples) = 0;
    [[nodiscard]] virtual bool schedules_locally() const {
        return false;
    }
    [[nodiscard]] virtual std::uint64_t start_resolution_ns() const {
        return 1;
    }
    virtual bool arm(std::uint64_t epoch, std::uint64_t start_ns, std::uint64_t total_samples,
                     LaunchGuard guard = {}) = 0;
    virtual SinkReport poll(std::uint64_t now_ns) = 0;
    virtual bool execution_started() const {
        return output_active();
    }
    [[nodiscard]] virtual bool output_active() const = 0;
};

class StreamEngine final : public execution::RfEngine {
  public:
    explicit StreamEngine(BlockSink& sink, FilterSelector* filters = nullptr)
        : sink_(sink), filters_(filters) {}
    execution::PadObservation pad_observation() const override {
        const auto pad = sink_.pad_observation();
        return pad.epoch == epoch_ ? pad : execution::PadObservation{};
    }
    StreamEngine(const StreamEngine&) = delete;
    StreamEngine& operator=(const StreamEngine&) = delete;
    std::uint64_t amplifier_lead_ns() const override {
        return sink_.amplifier_lead_ns();
    }
    std::uint64_t amplifier_tail_ns() const override {
        return sink_.amplifier_tail_ns();
    }
    std::uint64_t filter_preparation_ns() const override;
    std::string_view diagnostic() const override {
        return failure_;
    }
    bool set_frequency_correction_ppb(std::int32_t ppb) override;
    std::size_t preparation_memory_bytes(const execution::Job& job) const override;
    execution::PrepareResult prepare(const execution::Job& job) override;
    [[nodiscard]] bool schedules_locally() const override {
        return sink_.schedules_locally();
    }
    [[nodiscard]] bool owns_execution_plan() const override {
        return true;
    }
    bool schedule(const execution::Job& job, std::uint64_t start_ns,
                  const execution::LocalStartConditions& conditions) override;
    [[nodiscard]] std::uint64_t start_resolution_ns() const override {
        return sink_.start_resolution_ns();
    }
    [[nodiscard]] std::uint64_t completion_acknowledgement_ns() const override {
        return schedules_locally() ? maximum_completion_acknowledgement_ns : 0;
    }
    bool begin(const execution::Job& job, std::uint64_t start_monotonic_ns) override;
    execution::EngineReport poll(std::uint64_t monotonic_now_ns) override;
    execution::EngineReport observe(std::uint64_t) override;
    bool disable(std::uint64_t deadline_monotonic_ns) override;
    bool execution_started() const override {
        return sink_.execution_started();
    }
    [[nodiscard]] bool output_active() const override {
        return sink_.output_active();
    }

  private:
    execution::EngineReport poll_impl(std::uint64_t now_ns);
    static LaunchTarget project_clock(void* context);
    execution::LocalStartConditions start_conditions_{};
    bool submit_next(std::size_t slot);
    execution::EngineReport fail(std::uint64_t now_ns, const char* reason = "sink_rejected");
    std::int32_t correction_ppb_ = 0;
    const char* failure_ = "";
    BlockSink& sink_;
    FilterSelector* filters_;
    int filter_observation_ = -1;
    std::optional<execution::ExpanderObservation> expander_observation_;
    execution::EngineReport observed_;
    Plan plan_{};
    Waveform waveform_;
    std::optional<execution::PayloadDigest> job_;
    alignas(4) std::array<std::array<std::uint32_t, block_words>, 2> buffers_{};
    std::array<std::uint64_t, 2> valid_{};
    execution::EngineState state_ = execution::EngineState::Idle;
    std::uint64_t epoch_ = 0;
    std::uint64_t submitted_ = 0;
    std::uint64_t completed_ = 0;
    std::uint64_t consumed_ = 0;
    std::uint64_t start_ns_ = 0;
    std::uint64_t end_ns_ = 0;
    std::uint64_t last_poll_ns_ = 0;
    std::uint64_t launch_deadline_ns_ = 0;
    std::optional<std::uint64_t> launch_ns_ = {};
};

static_assert(sizeof(StreamEngine) <= 180 * 1024);
static_assert(sizeof(Plan) <= 4096);

} // namespace wsprrypico::rf
