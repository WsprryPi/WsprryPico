#include "rf/pio_dma_sink.hpp"

#include <algorithm>

namespace wsprrypico::rf {

bool PioDmaSink::halt_output(std::uint64_t deadline_ns) {
    hw_.force_inactive();
    if (observation_.rf_start_ns && !observation_.rf_off_ns && hw_.rf_inactive_verified())
        observation_.rf_off_ns = hw_.now_ns();
    const bool amplifier_inactive = !amplifier_ || amplifier_->deactivate();
    if (expander_boot()) {
        if (auto* chip = filters_->expander()) chip->cancel();
        // This callback has only a synchronous clamp deadline. Preserve the
        // first cleanup entry and let an actual stop caller shorten its limit.
        if (!cleanup_deadline_)
            cleanup_deadline_ = I2cController::deadline(hw_.now_ns(),
                std::min<std::uint64_t>(guard_.cleanup_timeout_ns, 100'000'000));
        // IRQ path: independent output overrides only. Leave the DMA spans and
        // the selector under worker ownership for deadline-bounded retirement.
        return false;
    }
    const bool filters_inactive = !filters_ || filters_->deactivate();
    if (observation_.enable_ns && !observation_.disable_ns && amplifier_inactive)
        observation_.disable_ns = hw_.now_ns();
    const bool stopped = hw_.halt(deadline_ns);
    const bool inactive = !hw_.active();
    if (indicator_ && inactive)
        indicator_->inactive();
    return stopped && inactive && hw_.rf_inactive_verified() && amplifier_inactive &&
           filters_inactive;
}

bool PioDmaSink::finish_expander(std::uint64_t until) {
    bool rf_off, ptt_safe, halted;
    {
        Guard lock(hw_);
        hw_.force_inactive();
        ptt_safe = !amplifier_ || amplifier_->deactivate();
        if (ptt_safe && observation_.enable_ns && !observation_.disable_ns)
            observation_.disable_ns = hw_.now_ns();
        if (cleanup_deadline_) until = std::min(until, *cleanup_deadline_);
        if (auto* chip = filters_->expander()) chip->cancel();
        halted = hw_.halt(until);
        rf_off = hw_.rf_inactive_verified();
        if (rf_off && indicator_) indicator_->inactive();
    }
    auto* chip = filters_->expander();
    if (!chip) return false;
    bool idle = chip->cleanup(rf_off, ptt_safe, hw_.now_ns(), until);
    if (!idle && chip->reopen_for_cleanup(hw_.now_ns()))
        idle = chip->cleanup(hw_.rf_inactive_verified(), ptt_safe, hw_.now_ns(), until);
    return halted && rf_off && ptt_safe && idle && hw_.now_ns() <= until;
}
bool PioDmaSink::stop(std::uint64_t deadline_ns) {
    bool expander_stopped = false;
    if (expander_boot()) {
        {
            Guard lock(hw_);
            // Retire pending launch before releasing the IRQ guard for I2C.
            state_ = execution::EngineState::Failed;
        }
        expander_stopped = finish_expander(deadline_ns);
    }
    Guard lock(hw_);
    // Also clean no-open and partially-open paths. Never short-circuit enable
    // cleanup behind a failed open/halt or an unconfirmed RF state.
    if (!(expander_boot() ? expander_stopped : halt_output(deadline_ns)) || output_active()) {
        state_ = execution::EngineState::Failed;
        return false;
    }
    if (indicator_)
        indicator_->inactive();
    state_ = execution::EngineState::Idle;
    cleanup_deadline_.reset();
    queue_ = {};
    head_ = queued_ = 0;
    tail_ = tail_submitted_ = false;
    guard_ = {};
    launch_ns_.reset();
    enable_ns_.reset();
    tail_deadline_ns_.reset();
    break_ns_.reset();
    selected_ns_.reset();
    filters_ready_ = false;
    submitted_ = accepted_ = dma_blocks_ = dma_samples_ = total_ = 0;
    return !output_active();
}

bool PioDmaSink::submit(std::uint64_t epoch, std::uint64_t sequence,
                        std::span<const std::uint32_t> words, std::uint64_t samples) {
    Guard lock(hw_);
    if (state_ == execution::EngineState::Idle)
        failure_ = "";
    if (state_ != execution::EngineState::Idle && state_ != execution::EngineState::Armed &&
        state_ != execution::EngineState::Running) {
        if (!*failure_)
            failure_ = "state_changed";
        return false;
    }
    if (epoch == 0 || sequence != submitted_ || (submitted_ && epoch != epoch_) || queued_ == 2 ||
        samples == 0 || samples > block_samples || words.size() != (samples + 31) / 32 ||
        (reinterpret_cast<std::uintptr_t>(words.data()) & 3U) != 0 ||
        accepted_ > max_duration_ns / 1000 * (sample_rate / 1000000) - samples ||
        (total_ && samples > total_ - accepted_) ||
        (submitted_ && accepted_ % block_samples != 0) ||
        (samples % 32 && (words.back() >> (samples % 32)) != 0)) {
        failure_ = "submit_contract";
        return false;
    }
    if (!submitted_) {
        pad_ = {};
        pad_.epoch = epoch;
    }
    if (!opened_) {
        if (!hw_.open(dispatch, this)) {
            failure_ = "open_rejected";
            return false;
        }
        opened_ = true;
    }
    epoch_ = epoch;
    queue_[(head_ + queued_) % 2] = {words, samples, sequence};
    ++queued_;
    ++submitted_;
    accepted_ += samples;
    if (state_ != execution::EngineState::Idle) {
        if (!hw_.dma(words.data(), static_cast<std::uint32_t>(words.size()), true, epoch,
                     sequence)) {
            failure_ = "dma_rejected";
            return false;
        }
        if (!queue_tail()) {
            failure_ = "tail_rejected";
            return false;
        }
    }
    return true;
}

bool PioDmaSink::queue_tail() {
    if (!tail_submitted_ && accepted_ == total_ && queued_ < 2) {
        if (!hw_.dma(&zero_, 10, false, epoch_, submitted_))
            return false;
        tail_submitted_ = true;
    }
    return true;
}

bool PioDmaSink::arm(std::uint64_t epoch, std::uint64_t start_ns, std::uint64_t total_samples,
                     LaunchGuard guard) {
    Guard lock(hw_);
    const bool selecting = filters_ && filters_->required();
    const auto preparation = amplifier_lead_ns() + (selecting ? filters_->preparation_ns() : 0);
    if (state_ != execution::EngineState::Idle || !opened_ || epoch != epoch_ || queued_ == 0 ||
        total_samples == 0 || total_samples > max_duration_ns / 1000 * (sample_rate / 1000000) ||
        accepted_ > total_samples ||
        (accepted_ < total_samples && accepted_ % block_samples != 0) || start_ns % 1000 != 0 ||
        start_ns <= hw_.now_ns() || hw_.inhibited() ||
        (amplifier_ && !amplifier_->timing().valid()) ||
        (amplifier_lead_ns() && (start_ns < amplifier_lead_ns() + 1'000'000 ||
                                 hw_.now_ns() >= start_ns - amplifier_lead_ns() - 1'000'000)) ||
        (selecting && (start_ns < preparation + 2'000'000 ||
                       hw_.now_ns() >= start_ns - preparation - 2'000'000))) {
        return false;
    }
    if (expander_boot() && !filters_->start_selection(epoch))
        return false;
    pad_ = hw_.verify_pad();
    pad_.epoch = epoch;
    if (pad_.rf_pin >= 0 && pad_.drive_ma < 0) {
        failure_ = "pad_verification_failed";
        return false;
    }
    start_ = start_ns;
    observation_ = {};
    observation_.epoch = epoch;
    observation_.configured = amplifier_ && amplifier_->enabled();
    if (amplifier_) {
        observation_.lead_ms = amplifier_->timing().lead_ms;
        observation_.tail_ms = amplifier_->timing().tail_ms;
    }
    total_ = total_samples;
    guard_ = guard;
    state_ = execution::EngineState::Armed;
    for (std::size_t i = 0; i < queued_; ++i) {
        const auto& block = queue_[(head_ + i) % 2];
        if (!hw_.dma(block.words.data(), static_cast<std::uint32_t>(block.words.size()), true,
                     epoch_, block.sequence)) {
            fault("arm_dma_rejected");
            return false;
        }
    }
    const bool alarm_ok = selecting && !expander_boot() ? hw_.retry_alarm(start_ - preparation - 2'000'000, epoch_)
                          : amplifier_lead_ns()
                              ? hw_.retry_alarm(start_ - amplifier_lead_ns() - 1'000'000, epoch_)
                              : hw_.alarm(start_, epoch_);
    if (!queue_tail() || !alarm_ok) {
        fault("arm_tail_or_alarm_rejected");
        return false;
    }
    return true;
}

void PioDmaSink::fault(const char* reason) {
    if (!*failure_)
        failure_ = reason;
    state_ = execution::EngineState::Failed;
    (void)halt_output(hw_.now_ns());
}

void PioDmaSink::dispatch(void* context, DriverEvent event) {
    static_cast<PioDmaSink*>(context)->event(event);
}

void PioDmaSink::event(DriverEvent event) {
    Guard lock(hw_);
    if (event.epoch != epoch_ ||
        (state_ != execution::EngineState::Armed && state_ != execution::EngineState::Running)) {
        return;
    }
    if (event.kind == DriverEventKind::Alarm) {
        if (tail_deadline_ns_) {
            finish_tail();
            return;
        }
        if (state_ != execution::EngineState::Armed) {
            return;
        }
        const auto deadline = guard_.deadline_ns ? guard_.deadline_ns : start_ + 1;
        const auto target = guard_.target(start_);
        if (!target.admissible || target.monotonic_ns >= deadline || hw_.inhibited()) {
            failure_ = "launch_clock_guard_rejected";
            state_ =
                halt_output(hw_.now_ns()) ? execution::EngineState::Missed : execution::EngineState::Failed;
            return;
        }
        start_ = target.monotonic_ns;
        if (expander_boot() && filters_->required() && (!filters_ready_ || !filters_->verify())) {
            fault("filter_settling_unconfirmed");
            return;
        }
        if (!expander_boot() && filters_ && filters_->required()) {
            auto now = hw_.now_ns();
            if (!break_ns_) {
                hw_.force_inactive();
                if (!hw_.rf_inactive_verified() || (amplifier_ && !amplifier_->deactivate()) ||
                    !filters_->deactivate()) {
                    fault("filter_break_unconfirmed");
                    return;
                }
                break_ns_ = hw_.now_ns();
                now = *break_ns_;
            }
            const auto lead = amplifier_lead_ns(), release = filters_->release_ns(),
                       settle = filters_->settle_ns();
            if (*break_ns_ > UINT64_MAX - release) {
                fault("filter_release_overflow");
                return;
            }
            const auto remaining_release =
                now < *break_ns_ + release ? *break_ns_ + release - now : 0;
            if (now < *break_ns_ || now > UINT64_MAX - remaining_release - settle - lead ||
                (!selected_ns_ && start_ < now + remaining_release + settle + lead)) {
                fault("insufficient_filter_preparation");
                return;
            }
            if (!selected_ns_) {
                const auto released = *break_ns_ + release;
                if (now < released) {
                    if (!hw_.retry_alarm(released, epoch_))
                        fault("filter_release_alarm_rejected");
                    return;
                }
                if (!hw_.rf_inactive_verified() || hw_.inhibited() ||
                    (amplifier_ && amplifier_->output_active_or_unknown()) ||
                    !filters_->activate()) {
                    fault("filter_selection_failed");
                    return;
                }
                selected_ns_ = hw_.now_ns();
                now = *selected_ns_;
            }
            if (now < *selected_ns_ || *selected_ns_ > UINT64_MAX - settle - lead ||
                start_ < *selected_ns_ + settle + lead || !filters_->verify()) {
                fault("filter_settling_unconfirmed");
                return;
            }
            if (now < *selected_ns_ + settle) {
                if (!hw_.retry_alarm(*selected_ns_ + settle, epoch_))
                    fault("filter_settle_alarm_rejected");
                return;
            }
            if (!filters_ready_) {
                filters_ready_ = true;
                if (!lead) {
                    if (!hw_.alarm(start_, epoch_))
                        fault("filter_rf_alarm_rejected");
                    return;
                }
            }
        }
        const auto lead = amplifier_lead_ns();
        if (lead) {
            auto now = hw_.now_ns();
            if (!enable_ns_) {
                if (start_ < lead || now > start_ - lead) {
                    failure_ = "insufficient_amplifier_lead";
                    state_ = halt_output(now) ? execution::EngineState::Missed : execution::EngineState::Failed;
                    return;
                }
                const auto activation = start_ - lead;
                if (activation > now && activation - now > 1'000'000) {
                    if (!hw_.retry_alarm(activation - 1'000'000, epoch_))
                        fault("lead_alarm_rejected");
                    return;
                }
                hw_.force_inactive();
                if (hw_.active() || hw_.inhibited() || !amplifier_->activate()) {
                    fault("amplifier_activation_failed");
                    return;
                }
                // Settling starts after completion of the checked enable write.
                now = hw_.now_ns();
                enable_ns_ = now;
                observation_.enable_ns = now;
                if (hw_.inhibited() || now > start_ - lead) {
                    fault("amplifier_activation_late");
                    return;
                }
                if (!hw_.alarm(start_, epoch_))
                    fault("rf_alarm_rejected");
                return;
            }
            if (start_ < *enable_ns_ || start_ - *enable_ns_ < lead) {
                failure_ = "shortened_amplifier_lead";
                state_ = halt_output(now) ? execution::EngineState::Missed : execution::EngineState::Failed;
                return;
            }
        }
        if (indicator_ && indicator_->enabled()) {
            const auto now = hw_.now_ns();
            // ARM and early alarm entry retain the non-TX cue. Only a valid
            // attempt at/after the local start requests the checked on write.
            if (now < start_ || !indicator_->request_launch()) {
                constexpr std::uint64_t retry_ns = 100'000;
                auto retry_now = hw_.now_ns();
                auto wake = std::max(start_, retry_now + retry_ns);
                bool queued = false;
                if (wake >= retry_now && wake < deadline) {
                    queued = hw_.retry_alarm(wake, epoch_);
                    if (!queued) {
                        // The SDK's cross-core timer lock may outlast the short
                        // target. Retry programming only once, using fresh time
                        // and headroom strictly inside the original deadline.
                        retry_now = hw_.now_ns();
                        if (retry_now < deadline) {
                            auto margin =
                                std::min<std::uint64_t>(10'000'000, (deadline - retry_now - 1) / 2);
                            margin -= margin % 1000; // SDK timer resolution.
                            wake = std::max(start_, retry_now + margin);
                            if (margin && wake >= retry_now && wake < deadline)
                                queued = hw_.retry_alarm(wake, epoch_);
                        }
                    }
                }
                if (!queued) {
                    failure_ = "launch_retry_alarm_rejected";
                    state_ = halt_output(hw_.now_ns()) ? execution::EngineState::Missed
                                                       : execution::EngineState::Failed;
                }
                return;
            }
        }
        const auto launch = hw_.launch(start_, deadline,
                                       {amplifier_, enable_ns_.has_value(),
                                        [](void* context) {
                                            auto& self = *static_cast<PioDmaSink*>(context);
                                            self.observation_.enable_ns = self.hw_.now_ns();
                                        },
                                        this,
                                        [](void* context) {
                                            const auto& self = *static_cast<PioDmaSink*>(context);
                                            return !self.filters_ || self.filters_->claim_launch();
                                        }});
        if (launch == LaunchResult::Rejected) {
            failure_ = "launch_driver_rejected";
            state_ =
                halt_output(hw_.now_ns()) ? execution::EngineState::Missed : execution::EngineState::Failed;
        } else if (launch == LaunchResult::Launched) {
            const auto observed = hw_.launch_observed_ns();
            if (observed < start_ || observed >= deadline) {
                fault("invalid_launch_boundary");
                return;
            }
            if (expander_boot()) filters_->capture_launch();
            launch_ns_ = observed;
            observation_.rf_start_ns = observed;
            start_ = *launch_ns_;
            state_ = execution::EngineState::Running;
        }
        return;
    }
    if (event.sequence < dma_blocks_) {
        return;
    }
    if (event.sequence != dma_blocks_ || event.kind == DriverEventKind::DmaError) {
        fault(event.kind == DriverEventKind::DmaError ? "dma_error" : "dma_sequence");
        return;
    }
    if (tail_) {
        // Ten zero words have entered an eight-word FIFO: every data word,
        // including the OSR word, has drained and a zero word has been emitted. No
        // frequency-bearing tail remains.
        if (state_ != execution::EngineState::Running || dma_samples_ != total_) {
            fault("tail_completion");
            return;
        }
        complete_rf();
        return;
    }
    if (queued_ == 0 || (state_ == execution::EngineState::Running && hw_.stalled())) {
        fault(queued_ == 0 ? "empty_dma_queue" : "pio_txstall");
        return;
    }
    dma_samples_ += queue_[head_].samples;
    ++dma_blocks_;
    queue_[head_] = {};
    head_ = (head_ + 1) % 2;
    --queued_;
    if (dma_samples_ == total_) {
        tail_ = true;
        if (!tail_submitted_)
            fault("missing_zero_tail");
    } else if (queued_ == 0 || !queue_tail()) {
        fault(queued_ == 0 ? "refill_starved" : "zero_tail_rejected");
        // Never chain into an unprepared or previously consumed buffer.
    }
}

void PioDmaSink::complete_rf() {
    if (tail_deadline_ns_ || cleanup_deadline_)
        return;
    hw_.force_inactive();
    if (!hw_.rf_inactive_verified() || hw_.inhibited()) {
        fault("rf_completion_unconfirmed");
        return;
    }
    if (indicator_)
        indicator_->inactive();
    const auto now = hw_.now_ns(), dwell = amplifier_tail_ns();
    observation_.rf_off_ns = now;
    observation_.normal_rf_completion = true;
    if (expander_boot() && launch_ns_) {
        const auto duration = (total_ * 1000 + sample_rate / 1'000'000 / 2) / (sample_rate / 1'000'000);
        if (now > I2cController::deadline(I2cController::deadline(*launch_ns_, duration),
                                          execution::RfEngine::maximum_completion_acknowledgement_ns)) {
            fault("rf_completion_acknowledgement_late");
            return;
        }
    }
    if (!dwell) {
        if (expander_boot()) {
            normal_expander_cleanup(now);
            return;
        }
        if (halt_output(now))
            state_ = execution::EngineState::Complete;
        else
            fault("tail_cleanup_failed");
        return;
    }
    if (now > UINT64_MAX - dwell) {
        fault("tail_deadline_overflow");
        return;
    }
    tail_deadline_ns_ = now + dwell;
    if (!hw_.retry_alarm(*tail_deadline_ns_, epoch_))
        fault("tail_alarm_rejected");
}

void PioDmaSink::finish_tail() {
    const auto now = hw_.now_ns();
    if (!tail_deadline_ns_ || state_ != execution::EngineState::Running)
        return;
    if (hw_.inhibited() || hw_.active()) {
        fault("tail_inhibited_or_rf_active");
        return;
    }
    if (now < *tail_deadline_ns_) {
        if (!hw_.retry_alarm(*tail_deadline_ns_, epoch_))
            fault("tail_retry_rejected");
        return;
    }
    if (expander_boot()) {
        normal_expander_cleanup(now);
        return;
    }
    if (halt_output(now))
        state_ = execution::EngineState::Complete;
    else
        fault("tail_cleanup_failed");
}

void PioDmaSink::normal_expander_cleanup(std::uint64_t now) {
    if (cleanup_deadline_) return;
    const bool ptt_safe = !amplifier_ || amplifier_->deactivate();
    if (!ptt_safe || !hw_.rf_inactive_verified()) {
        fault("filter_cleanup_prerequisite_failed");
        return;
    }
    if (observation_.enable_ns) observation_.disable_ns = now;
    if (auto* chip = filters_->expander()) chip->cancel();
    cleanup_deadline_ = I2cController::deadline(now, std::min<std::uint64_t>(guard_.cleanup_timeout_ns, 100'000'000));
}
void PioDmaSink::service_expander() {
    auto* chip = filters_->expander();
    if (!chip) return;
    std::optional<ExpanderSelector::Command> command;
    std::optional<std::uint64_t> cleanup;
    std::uint64_t until = 0;
    {
        Guard lock(hw_);
        if (state_ == execution::EngineState::Running && cleanup_deadline_)
            cleanup = cleanup_deadline_;
        else if (state_ == execution::EngineState::Armed && filters_->required() && !filters_ready_) {
            const auto now = hw_.now_ns(), lead = amplifier_lead_ns();
            const auto target = guard_.target(start_);
            if (!target.admissible || hw_.inhibited() || !hw_.rf_inactive_verified() ||
                (amplifier_ && amplifier_->output_active_or_unknown()) || chip->faulted()) {
                fault("filter_prepare_inhibited");
                return;
            }
            if (target.monotonic_ns < lead + filters_->preparation_ns() + 1'000'000) {
                fault("insufficient_filter_preparation");
                return;
            }
            if (now < target.monotonic_ns - lead - filters_->preparation_ns() - 1'000'000) return;
            const auto ready_by = target.monotonic_ns - lead;
            if (now > ready_by) {
                fault("insufficient_filter_preparation");
                return;
            }
            if (!break_ns_) {
                if (!chip->known_idle()) {
                    fault("filter_idle_unconfirmed");
                    return;
                }
                if (const auto mid = filters_->settings().i2c->intermediate)
                    command = chip->make_command(SelectorStage::Intermediate, *mid);
                else
                    break_ns_ = now;
            }
            if (!command && !selected_ns_ && break_ns_ &&
                now >= I2cController::deadline(*break_ns_, filters_->release_ns()))
                command = chip->make_command(SelectorStage::Selected, filters_->target_byte());
            if (selected_ns_ && now >= I2cController::deadline(*selected_ns_, filters_->settle_ns()))
                filters_ready_ = filters_->verify();
            until = ready_by - filters_->settle_ns();
        }
    }
    if (cleanup) {
        const bool done = finish_expander(*cleanup) && !chip->faulted();
        Guard lock(hw_);
        state_ = done ? execution::EngineState::Complete : execution::EngineState::Failed;
        if (!done) failure_ = "filter_idle_unconfirmed";
        if (done) cleanup_deadline_.reset();
    } else if (command) {
        const auto receipt = chip->perform(*command, until);
        Guard lock(hw_);
        if (!chip->accept(receipt) || state_ != execution::EngineState::Armed) {
            fault("filter_write_unconfirmed");
            return;
        }
        if (command->stage == SelectorStage::Intermediate) break_ns_ = hw_.now_ns();
        else selected_ns_ = hw_.now_ns();
    }
}
SinkReport PioDmaSink::poll(std::uint64_t) {
    if (expander_boot()) service_expander();
    Guard lock(hw_);
    auto report = report_locked();
    if (expander_boot() && filters_->expander()) report.expander = filters_->expander()->observation();
    return report;
}
SinkReport PioDmaSink::report_locked() {
    const auto now_ns = hw_.now_ns();
    if (state_ == execution::EngineState::Running && !tail_ && hw_.stalled()) {
        fault("pio_txstall");
    }
    // The zero-tail descriptor chains directly to the hardware stop channel.
    // Once the final data IRQ established tail_ and hardware is inactive, all
    // ten zero words have crossed the eight-word FIFO and the stop write has
    // executed. That is authoritative completion even if tail DMA IRQ entry is
    // delayed; requiring the software IRQ first creates a false DEVICE_FAULT
    // window after output is already safely low.
    if (state_ == execution::EngineState::Running && tail_ && !hw_.active()) {
        complete_rf();
        if (tail_deadline_ns_ && (now_ns >= *tail_deadline_ns_ || hw_.inhibited()))
            finish_tail();
    }
    // A failed stop may later become verifiably inactive. Pending activation
    // is the exception: Armed retains its request while waiting for the LED.
    if (indicator_ && state_ != execution::EngineState::Armed && !hw_.active())
        indicator_->inactive();
    if (state_ == execution::EngineState::Complete) {
        return {state_,     epoch_,
                submitted_, total_,
                now_ns,     output_active(),
                launch_ns_, execution::ChainPhase::Inactive,
                {},         filters_ ? filters_->observation() : -1};
    }
    if (cleanup_deadline_ && state_ == execution::EngineState::Running) {
        return {state_, epoch_, submitted_, total_, now_ns, output_active(), launch_ns_,
                execution::ChainPhase::Cleanup, cleanup_deadline_, filters_->observation()};
    }
    if (tail_deadline_ns_ && state_ == execution::EngineState::Running) {
        return {state_,
                epoch_,
                submitted_,
                total_,
                now_ns,
                output_active(),
                launch_ns_,
                execution::ChainPhase::Tail,
                tail_deadline_ns_,
                filters_ ? filters_->observation() : -1};
    }
    if (state_ != execution::EngineState::Running) {
        return {state_,
                epoch_,
                0,
                0,
                now_ns,
                output_active(),
                launch_ns_,
                state_ == execution::EngineState::Armed
                    ? (enable_ns_                         ? execution::ChainPhase::Lead
                       : filters_ && filters_->required() ? execution::ChainPhase::Selecting
                                                          : execution::ChainPhase::Waiting)
                : state_ == execution::EngineState::Failed ? execution::ChainPhase::Fault
                                                     : execution::ChainPhase::Inactive,
                {},
                filters_ ? filters_->observation() : -1};
    }
    const auto elapsed = now_ns > start_ ? std::min(now_ns - start_, max_duration_ns) : 0;
    // Conservative nominal-clock progress; DMA completion is FIFO delivery, not RF timing.
    const auto samples =
        std::min({elapsed * (sample_rate / 1000000) / 1000, dma_samples_, total_ - 1});
    return {state_,
            epoch_,
            std::min(dma_blocks_, samples / block_samples),
            samples,
            now_ns,
            output_active(),
            launch_ns_,
            execution::ChainPhase::Rf,
            {},
            filters_ ? filters_->observation() : -1};
}

} // namespace wsprrypico::rf
