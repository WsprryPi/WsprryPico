# Proposed GPS/PPS calibration for direct GPIO and Si5351 WSPR

**Status — design and qualification proposal only.** Evaluate two independent improvements against measured RF output. Can continuous rolling PPS measurements improve direct GPIO accuracy during successive frames? Can five GPS seconds of 10 MHz CLK2 counts improve CLK0 accuracy between frames? Neither path may cost an otherwise eligible start. Keep the existing production path until the conducted comparison passes. No new operator setting, pin, forced idle slot, or change to the meaning of a zero in the frequency list is proposed.

The [Time of Transmission plan](#time-of-transmission-relative-to-utc) adds a separate RF onset measurement to the same WSPR trials. Frequency accuracy and UTC launch accuracy have independent acceptance criteria.

The reviewed sources are WsprryPico `b5d0f55d0a227f4155d32a8670b1d5b1da78db93` and WsprryPi `300b414a4549e2cc4731dc78d22a65b1d7ed2b26`. See [GPS/PPS discipline](gps-pps.md), [Si5351 operation](si5351.md), and the [earlier board C campaign](https://github.com/WsprryPi/WsprryPico/blob/4b105eab81d587d771d7c69d1cab3444d2d9109b/engineering/development/gps-pps-validation.md). Historical wiring, receiver delays and measurements require confirmation for this campaign. CLK2 bleed-through remains an open question.

## One selection policy, independent measurements

| Decision | Direct GPIO | Si5351 |
|---|---|---|
| Measured oscillator | Pico crystal via the raw timer, subject to a verified shared clock tree | Si5351 reference via the uncorrected CLK2 plan |
| Observation | Elapsed raw timer ticks across qualified PPS intervals | Cumulative CLK2 edge counts at the same qualified PPS transitions |
| Acquisition | Continuous across idle, preparation, RF and cleanup | Only while the RF owner permits loopback |
| Rolling windows | 10, 30 and 60 s | 5, 10, 30 and 60 s within one uninterrupted capture |
| Decision deadline | Existing preparation time, no extra wait | Bounded handoff before preparation |
| Operator control | Automatic direct GPIO RF correction and direct manual trim | Automatic Si5351 correction and its own manual trim |

Keep the existing GPS receiver pairing and μChrony UTC discipline. GPS serial messages label pulses. Only qualified PPS intervals provide automatic RF calibration. NTP and browser time retain their existing UTC roles. Do not derive RF error from the slewed virtual clock or count the same PPS evidence as a second independent reference. Continue ordinary timekeeping when automatic RF correction is disabled. Do not enable correction, change wiring assumptions or introduce a new fallback automatically.

### Common estimator and selection

In `src/time/gps_calibration.{hpp,cpp}`, keep the endpoint adapters separate. Feed one bounded window evaluator with source identity, uninterrupted sample sequence, actual elapsed units, expected units, span, final raw observation time, uncertainty components and generation. Compute signed ppb from the ratio of actual to expected units. Round once for the candidate and propagate conservative bounds outward. Keep independent timer and synthesizer histories, even when both observe the same PPS train. Share arithmetic, validation, selection and diagnostics, never samples, oscillator errors, residual trims or learned drift coefficients.

1. **Collect.** Produce candidates only from contiguous qualified endpoints. Keep the latest complete candidate for each span and the last selected estimate per source. Preserve the original endpoint time. A missing shared PPS breaks both partial histories. Loss of CLK2 alone breaks only the synthesizer history. After interruptions, old estimates remain eligible only under the existing holdover rules.
2. **Admit.** At the first LOAD of an independent job or pair, use a single coherent snapshot and current raw time. Require a healthy bound clock, correct source and boot, active plan and configuration, qualified GPS pairing, no latched disagreement, valid generation, configured maximum age and the existing correction and uncertainty limits. Recheck eligibility if a competing update invalidates the snapshot. Never cross a reboot, oscillator replacement or invalidated clock binding. Never substitute another engine's calibration.
3. **Rank.** For each survivor evaluate a conservative score in ppb at the same decision time. Sum its endpoint measurement bound, validated within-window drift allowance and holdover growth from the actual final endpoint. Charge each term once. Apply the existing admission policy independently. Exclude physically inconsistent intervals and unstable fits using thresholds fixed on separate training data. If otherwise valid candidates have incompatible error intervals after accounting for drift, withhold the disputed correction and report the conflict. Do not treat overlapping windows as independent. Choose the lowest score, then newest endpoint, then longest span. Until the drift model is verified for that source, evaluate in observation-only mode.
4. **Apply.** In `src/standalone/frequency_policy_engine.cpp` use the boot-active engine and its own automatic enable flag. Retain manual-only operation. Compose residual trim exactly once when automatic correction is enabled. Commit the snapshot only on successful preparation. Freeze it through cleanup and across both frames of a Type 2/3 pair. Retain existing stop, fault and inhibit behavior. On release clear the job snapshot without erasing valid live history.
5. **Trace.** Distinguish the latest completed observation, each candidate and its rejection reason, the selected generation at LOAD, and the actual effective correction supplied to the engine. Join these records by boot, engine, oscillator, capture epoch, observation sequence and job or pair ID. A newer observation cannot alter an accepted job. Keep diagnostic details in bounded traces. Preserve the distinction between live GPS status and frozen job provenance on both clients.

## Continuous direct GPIO calibration

The current `PpsCalibration::observe` grows its raw-timer span from 10 through 60 seconds and then resets its first endpoint. It already accepts observations during RF. For the proposed RF estimator use a rolling history of 61 qualifying endpoints. Leave the GPS observation stream feeding μChrony independent of this history. At 10 seconds there are eleven edges. At steady state a new 60-second candidate is available each second. Keep the current estimator as a replay control, including its intermediate spans. Compare short-history performance during the first minute before retiring it.

1. **Verify the clock relationship.** Retain the checks in `src/standalone/pico/main.cpp` for the 12 MHz XOSC reference, TIMER0 tick source and divisor, locked system PLL, and 138 MHz system and RF sample clocks. Recheck binding at observation and selection. Configuration evidence establishes a shared oscillator only. On clock changes or lost binding, invalidate affected history and preserve the existing inhibit policy. No RF feedback pin, extra PIO state machine or CLK2 transaction is needed.
2. **Acquire continuously.** Use the original raw PPS timestamps from the existing GPS input and the qualified UTC interval count. Compute `1e9 × (elapsed_raw_ns / (N × 1e9) − 1)` ppb for N whole seconds. A fast raw timer gives a positive error. Retain input bounds, sequence, leap and UTC continuity checks. A late RMC label cannot rewrite an earlier correction. Reset the affected partial history on a discontinuity. A CLK2 pause, RF start, RF end or ordinary NTP slew must never reset the timer history.
3. **Protect transmission.** Keep processing off the PIO/DMA refill and alarm paths. Measure IRQ latency, missed captures, queue overflow and refill slack. Leave the live system PLL, timer tick, waveform, symbol lengths and scheduled start untouched. Pass correction through the existing direct frequency planner before preparation. Do not change an armed or running stream. Never defer a GPIO job to wait for a newer PPS edge.
4. **Exercise the actual boundary.** With 120 s starts, preparation can become eligible at T−10 s, while the previous transmission ends at T−9.408 s. The scheduler may prepare as soon as the previous job releases ownership. Expect to use evidence collected during RF. Score the newest fully qualified endpoint available at selection, allowing for serial delay. Do not require a post-transmission observation or a five-second gap.

## Si5351 timing decision

A 110.592 s frame leaves 9.408 s between consecutive 120 s starts. The existing scheduler can enter preparation ten seconds early, so the next job can take ownership immediately after cleanup. The existing reference monitor discards interrupted captures and uses a 12 s window for a qualified ten-second GPS measurement. Changing the clock frequency alone cannot free the gap.

Use the following provisional budget for two independent Type 1 frames with established GPS lock. T is the next scheduled RF start. All times are ideal UTC offsets. Instrument the actual deadlines against the monotonic clock, including UTC mapping changes, launch error, RF tail, switching and cleanup.

| Relative to T | Example UTC | Required event |
|---|---|---|
| −120 s | 00:01.000 | Start previous frame with correction frozen and CLK2 disabled |
| −9.408 s | 01:51.592 | Nominal end of RF. Confirm CLK0 off, finish cleanup, restore and settle CLK2, arm the counter |
| −9 s | 01:52.000 | First usable PPS edge. Only 408 ms nominal startup margin |
| −8 to −4 s | 01:53–01:57 | Five further edges. Snapshot six counts spanning five complete seconds |
| −4 to −2.5 s | 01:57–01:58.500 | Stop capture, confirm CLK2 disabled, finish final GPS association and evaluate the estimate |
| −2.5 s | 01:58.500 | Provisional latest handoff to normal scheduling, earlier if required by measured preparation cost |
| −2 s | 01:59.000 | Existing minimum scheduling lead, including the second eligibility check before reservation |
| 0 | 02:01.000 | Start the next frame at its original UTC epoch |

The 1.5 s validation allowance must cover the last PPS-to-RMC start delay, serial transmission through checksum and line ending, queueing and processing. Board C previously used 600–999 ms for the first character. A separate trial used up to 1,200 ms. At 9,600 baud, 82 characters at ten bits each take another 85.4 ms. The latter case leaves about 215 ms before handoff. Measure actual latency under load. Never widen receiver association limits just to fit.

If the first edge is missed, a later five-second capture ends at T−3 s and leaves at most 500 ms to the proposed handoff. That is already shorter than the historical 600 ms minimum RMC delay. Abandon that attempt on this receiver profile. Never shorten the measurement, move the slot, or wait past handoff.

Budget both ends of the gap before deferring work. Let A be the worst time from handoff through the last eligibility check, B the worst time from handoff through successful ARM, L the required ARM lead with the actual filter and amplifier, and M a measured guard for poll jitter and mapping uncertainty. Reserve at least `max(2.5 s, 2 s + A + M, B + L + M)` before T. Take L from the boot-time `JobService` configuration, which already includes hardware lead and settling. Do not double count those intervals.

Before starting, require that the final edge plus the worst bounded time for RMC completion, validation, owner acknowledgement and verified clock shutdown fits before handoff. Reserve shutdown time even if no PPS arrives. Recompute on every schedule or clock-model change, only advancing the stop deadline within one attempt. A new request cannot revive a cancelled attempt. Do not use idle status alone as authorization. A prepared Si5351 plan can still report Idle.

Bound cleanup, amplifier tail, I²C transactions, lock, settling, PIO arming and startup phase separately. Measure extremes with storage writes, logging and network activity. A late start or long tail can consume the entire 408 ms. If either budget fails, use a valid retained estimate without waiting. Exclude profiles with unbounded delays from the consecutive-refresh claim.

## Opportunistic Si5351 calibration whenever RF is idle

Use one RF-owner acquisition path for both short gaps and long idle time. Enable the CLK2 candidate only for an eligible boot configuration with Si5351 automatic correction, qualified GPS/PPS and the specified loopback. Leave manual-only operation, configurations without GPS and trusted timer use alone on their existing paths. Direct GPIO follows its own continuous acquisition policy. Do not cause RF output on hardware where loopback is disabled. A disabled schedule may provide idle time when normal reference operation is permitted. A hard inhibit, reset, maintenance, background suspension, pending RF claim, unsafe clock state or uncertain output always takes priority.

### 1. Start promptly

After boot qualification or confirmed RF cleanup, start once the output and bus are available. Require stable CLK2 and a complete inactive-to-active transition. Collect while idle even when the next start is distant or unknown. A zero entry, closed solar window or disabled schedule may create time, but calibration must never consume an entry or move a watermark.

### 2. Publish checkpoints without restarting

Keep a bounded history of the last 61 qualified endpoints within one uninterrupted capture. At each accepted PPS consider windows of 5, 10, 30 and 60 seconds ending on that edge whenever available. A five-second result does not switch CLK2 off if there is still useful idle time. Reevaluate once per second past 60 seconds. At a deadline use only the qualified evidence available by that point. Never combine intervals across missing pulses, clock stops, plan changes or reboots. Prove memory and counter rollover handling for multi-hour idle, including several 32-bit wraps.

At nominal rate a 60 s difference is 600 million counts. Use unsigned modular subtraction in the correct direction for a decrementing counter and a wider type for scaling. Verify continued decrement through zero, including the fall-through path of a PIO conditional decrement.

### 3. Yield immediately

On a preparation deadline or competing authorized operation, stop counting, verify CLK2 shutdown and discard partial work. Preserve completed qualified estimates at their original ages.

Seal the final hardware endpoint before disabling CLK2, retaining the capture ID and pulse sequence while waiting for the matching RMC report. Finish that validation before the decision deadline. Discard pending records on timeout, a conflicting generation or an unconfirmed shutdown. Preserve the original final PPS time for freshness. Never revise a frozen job. Restart with an empty endpoint history after cleanup. No background restart during a prepared, armed or active job.

For example, with a verified 120 s cadence, independent Type 1 frames and `20m 20m 0`, the second frame ends at 03:51.592 after a 00:01 first start. The skipped 04:01 start leaves 129.408 s before 06:01. Even handing back at 05:51 leaves 119.408 s before subtracting cleanup and settling. That permits a full 60 s observation and subsequent rolling updates. The purpose is to use existing silence without requiring a zero entry.

## Implementation order and Si5351 integration

Start with baseline traces and a shared host replay evaluator. Compare both adapters against the existing estimates in observation-only mode. Integrate direct GPIO first without changing its scheduler. Qualify the separate Si5351 acquisition and handoff before enabling it. Keep promotion decisions independent. A failed CLK2 experiment must not change GPIO timing, and GPIO success cannot qualify the Si5351 path.

### 1. Establish the baseline and instrument deadlines for each engine

For both engines trace PPS sequence, associated UTC, RMC completion, raw timer intervals, calibration selection, reservation, ARM, RF edges and cleanup. Use bounded RAM records with drop counts and drain outside critical sections. For GPIO include DMA refill deadlines and stream continuity. For Si5351 add reference start, first stable cycle, count snapshots, output mask and power-down readback. Record stock 1 MHz results and floor measurements before changing the synthesizer. Establish whether the first 408 ms is consistently available.

### 2. Separate the feedback plan from transmit correction

In `src/rf/si5351_plan.cpp`, share one reference plan between idle and transmit preparation. Keep the existing PLLA target and high-band planning independent of PLLB. In particular, the current transmit plan copies its original PLL divider into the loopback plan. Update both the cold and preserved-reference paths and compare their register images.

Evaluate PLLB at 880 MHz with an even divide by 88 for CLK2, initially 2 mA, for both 25 and 27 MHz references. Verify legal register encoding, actual synthesized frequency, lock, and no PLLA disturbance or feedback retuning by manual or automatic correction. Keep CLK0 on PLLA.

Check the inclusive 10 MHz limit in `reference_measurement.cpp`, logging, units, rounding and all nominal-frequency consumers. Validate both signs of reference error. Retain the existing non-GPS and direct GPIO behavior.

### 3. Prototype a PIO observer alongside existing PPS capture

Claim one free state machine and program space dynamically. Observe input-only GP7 and the configured PPS pin, historically GP3, through synchronized inputs without changing GPIO mux, pulls, direction, PPS polarity or existing PWM ownership. Verify allocation with CYW43, GP14 capture and all supported boot profiles. Release claims on failure. Report resource failure as a failed measurement and preserve the existing timer path.

### 4. Count without interruption

At 138 MHz there are 13.8 instructions per 10 MHz cycle. Wait for each CLK2 low and rising transition, sample PPS at the same point per cycle, decrement a 32-bit counter once per cycle and publish one cumulative snapshot on each configured active PPS edge. Require an inactive level before the first edge and between pulses. Prove the longest instruction path, including snapshot and branch paths, reaches the next low and high in time. Verify both polarities, pulse widths, input synchronizer skew and duty-cycle margins.

Use bounded FIFO service or DMA with explicit overrun detection. Never stall the counting loop to service the CPU. A stalled clock needs an independent monotonic watchdog.

### 5. Bind snapshots to the existing discipline

Preserve the PPS interrupt, raw timestamps, GPS serial parser, RMC association, μChrony GPS/NTP arbitration and independent timer calibration history. Match each snapshot uniquely to the original accepted pulse sequence and UTC label, even when RMC crosses the following PPS.

Use an acquisition epoch plus an independent event ordinal and a bounded raw-time bracket for each FIFO arrival. Require exactly one matching hardware pulse within that bound. Flush pending data at each restart and reject delayed batches whose correspondence cannot be proven. CPU timestamps establish identity only, never the gate duration. Prove the association with a bounded timing relationship and independent sequence checks. Discard ambiguous starts, missing or extra pulses, dropped records, invalid UTC, leap exclusions, source disagreement, clock changes and mixed boot, capture or plan generations.

The current `src/standalone/pico/main.cpp` passes an observation to calibration separately from the return value of GPS clock admission. Specify and test independent evidence for receiver pairing, acceptable PPS interval quality and source authority at selection. A serial label alone is insufficient. A CLK2 restart clears only its own partial window. Continue PPS and NTP service throughout transmission. NTP supplies UTC evidence only. No feedback from the corrected virtual clock into the RF estimate.

### 6. Calculate and qualify the RF estimate

In `src/time/gps_calibration.cpp` add a distinct edge-count calculation for the synthesizer and make `Calibration::fresh` distinguish qualified five-second estimates from the current ten-second minimum. For the short window require six consecutive qualified endpoints and five one-second increments. For each longer window require every intervening endpoint.

Check each increment for plausibility before differencing the first and last counts. Compute signed error as `1e9 × (edge_count / (5 × planned_CLK2_Hz) − 1)` in ppb, positive for a fast oscillator. Use the achieved nominal frequency from the same clock plan as the counted output. A positive error must lower the programmed frequency. Check that the resulting change appears once at CLK0 with positive, negative and zero residual trim. Distinguish a newly published candidate from the estimate actually selected at LOAD and bind the latter to that job's reported generation.

Avoid the current IRQ timestamp normalization for directly sampled PPS counts. Retain the ten-second minimum for timer calibration and the existing windows for ordinary trusted-reference measurements. Preserve the original observation time, uncertainty growth, configured age limit, RAM-only lifetime and once-only manual residual composition.

### 7. Integrate with RF ownership

In `src/standalone/scheduler.cpp` defer only the eligible next independent Si5351 WSPR intent, before CLAIM, durable reservation or rotation consumption. Recheck the clock model, slot, settings revision, schedule eligibility, ownership and stop state at handoff.

In `reference_monitor.cpp` and `si5351_engine.cpp` prevent background restart after capture handoff until the job releases ownership. Use a reference-only hold. The existing engine-wide `background_suspended_` also blocks prepare and ARM. Bind the request and acknowledgement to the job candidate and generation, release on cancel or refusal, and reject stale acknowledgements.

Verify both CLK2 output disable and driver power-down before priming CLK0. Refuse transmission on unknown shutdown state. Freeze the selected correction through cleanup and across both frames of a Type 2/3 pair. Never delay a pair's second frame to recalibrate. Preserve CW priority, external ownership, cancellation and no-repeat semantics.

### 8. Coordinate reporting before enabling the feature

The current Pico `src/network/web/gps.js`, Pi `src/device_management/gps_contract.hpp` and Pi `WsprryPi-UI/data/gps.js` reject spans below ten seconds. Audit the schema, generated assets, runtime producers, clients, adapters and diagnostics on both refs. Admit an exact five-second synthesizer span only for the defined measurement, preserving timer and other existing bounds. Never label it ten seconds. Follow the current prerelease control policy and keep transport and storage independent. If coordination is incomplete, keep the candidate experimental.

Keep the five-second GPS result in `synthesizer_calibration` only. Define that exact span as the PIO case there, rejecting it for `timer_calibration` and the Si5351 `reference_measurement`. Preserve existing valid 10–60 s reports. Both Si5351 browser validators and Pi `src/device_management/configuration.cpp` independently enforce a ten-second minimum on the latter measurement. Its raw-timer ratio can feed μChrony under the trusted-local policy. Never feed a PPS-derived estimate back as an independent time reference or refresh its 30 s lifetime from PIO activity.

The current monitor disables CLK2 after each completed raw measurement. Separate output ownership from measurement completion so a rolling GPS window can coexist with ordinary bounded PWM measurements. Only one owner controls the clock. Test simultaneous trusted-local and automatic RF use, ensuring PWM restarts do not break PIO continuity, and PIO cannot keep a stale trusted measurement alive. Verify physical output continuity and ensure each path invalidates on a real clock interruption. Do not relax the ordinary 10 MHz nominal upper limit or hide out-of-range plan rounding by clamping.

## Accuracy and failure policy

For GPIO, a 1 µs differential timestamp error contributes 100, 33.3 or 16.7 ppb over 10, 30 or 60 seconds respectively. This is a sensitivity calculation. Two 200 µs endpoint allowances, as in the historical setup, contribute about 6,667 ppb over 60 seconds under the existing conservative sum. Do not lower configured uncertainty to reach a target. Verify receiver jitter and capture latency independently under RF load. A raw timer estimate cannot detect every output-specific error, including direct synthesis quantization and heating after selection. Measure the actual carrier.

For either engine, retain the current admission checks separately from experimental ranking. Score the uncertainty at selection and project drift to RF end for analysis. Do not include the same endpoint error twice. Fit source-specific drift allowances using independent training traces, lock them before confirmation, and report an inconclusive result if ranking cannot be justified.

At 10 MHz the nominal difference is 50,000,000 counts. One count is 20 ppb, about 0.282 Hz at 14.0971 MHz. A 100 ns differential endpoint error adds another 20 ppb over five seconds. A 1 µs error adds 200 ppb. Constant cable and receiver delay can cancel. Pulse-to-pulse changes, sampling ambiguity, missing edges, reference synthesis error, heating and post-measurement drift do not necessarily cancel.

Establish a conservative bound using measured or specified PPS interval stability, sampling and count quantization without double counting the same error, reference plan residual, and oscillator drift through the end of the frame. The historical 100 µs receiver and capture allowances do not establish nanosecond stability. Keep UTC uncertainty separate. Do not substitute the 500 ppb trusted-reference default for measured GPS interval quality. Compare the predicted bound with an independent reference. A good mean with unbounded outliers fails.

Keep the measured RF target separate from firmware admission. The existing 50,000 ppb/hour holdover allowance in `src/time/gps_calibration.cpp` adds 56 ppb by launch for a four-second-old endpoint and 1,592 ppb by the end of that 110.592 s frame. This conservative growth rule cannot certify a 50 ppb guarantee. Retain it and the existing freshness checks. A tighter guaranteed bound would require separate oscillator stability evidence and policy review.

An interrupted measurement never extends the schedule deadline or makes a previous correction younger. Retain an existing estimate only when it still passes all age, binding, disagreement and quality checks. With automatic calibration selected and no admissible correction, refuse the job and record the reason. With uncertain CLK2 shutdown, inhibit RF regardless of the quality of a retained estimate. A healthy no-skip goal never overrides an interlock.

## Qualification gates

These proposed targets and test ceilings confer no authority to operate hardware. Record a separate approved budget before testing. Each ceiling includes aborted attempts. Count reference-on time, radiating output time and wall time separately. Agree the accuracy target, available equipment, exposure budget and restoration procedure before live work.

Both engines require gate A, verified board identity, a receive-chain baseline and the common RF criteria. Gates B and C are specific to Si5351. Run them on an observation-only engineering candidate before allowing the new CLK2 estimator to control RF. Direct GPIO needs no CLK2 gate. Repeat affected checks against the actual release candidate after any material change. A failed gate stops promotion. Report incomplete and inconclusive cases separately.

Before either live trial, verify board serial and device identity, exact build and installed bundle, boot pin map, power, clock tree, GPS wiring and pairing settings, load, instruments and reference lock. Preserve the original settings and installer bundle. Use the shared installer with same-board verification and postboot readback. Use an isolated conducted path. No antenna or live station interruption is assumed.

### A. Software and resource checks

- Feed identical, independently generated PPS and serial traces through the existing and proposed estimators. Compare GPIO estimates at seconds 9, 10, 11, 29, 30, 59, 60, 61, 69 and 70, then over multiple minutes. Require fresh rolling updates across the old reset boundary. Compare a static oscillator, monotonic warm-up, cooling after RF, a frequency step, jitter and a missed observation. Check every candidate against an independent interval calculation. A five-second timer result must fail.
- Use opposite known errors for the two oscillators on the same PPS train. Check opposite correction signs, stable source IDs and separate trim, freshness, invalidation and generations. Stop CLK2 mid-window and prove the timer estimate continues. Inject a shared PPS gap and prove neither window bridges it. Boot the other engine and prove no RAM history survives. Exercise manual-only, disabled GPS, stale automatic correction, disagreement, out-of-order records and concurrent clock updates at LOAD. A rejected or aborted prepare must leave no partial job selection.
- For direct GPIO, test lost PLL lock, wrong timer divisor and sample clock mismatch. Replay busy DMA, flash stalls and serial backlogs across symbol boundaries. Verify no extra PIO/DMA claims, dropped or duplicated samples, changed alarm ownership, CLK2 access or deferred starts. Check the same programmed correction and event plan before and after every accepted PPS during a frame. Repeat across the pair boundary and verify live updates remain available to the next independent job.

- Assemble the real PIO program and cycle-test every branch with phase sweeps, 40–60% duty cycle, ±100 ppm input offsets, either PPS polarity, count wrap, stalled input, partial first pulses and FIFO starvation. Compare the assembled instruction stream with an independent edge oracle. Require no lost whole cycles and characterize the endpoint ambiguity when PPS and CLK2 arrive together. Exercise precise zero, one and two-cycle changes around every FIFO write and counter wrap. Count only one snapshot per active transition for either polarity. At 10 MHz a 32-bit counter wraps in about 429.5 seconds.
- Exercise known positive and negative oscillator errors, wrong nominal frequency, late and malformed RMC, GPS-only and NTP-only operation, source agreement and conflict, loss, recovery, reboot and holdover expiry. Prove unchanged PPS timer history and UTC source decisions with identical input traces. Inject timing faults immediately before and after handoff, failed I²C writes, failed shutdown verification, stop, configuration changes, clock steps, stale reservations and missed deadlines. Check that a skipped or paired occurrence consumes exactly its intended rotation entries.
- Replay gaps of 0, 4.999, 5, 9.408, 10, 30, 60 and 129.408 seconds with swept PPS phase and varying shutdown and RMC delays. Test the exact deadline and either side of each boundary. Five elapsed seconds alone do not guarantee six edges. Interrupt every checkpoint with a job or stop. Verify that only complete qualified windows survive, rolling estimates expire correctly and a longer window does not mask a temperature ramp. Replay several counter wraps, dropped FIFO words, a duplicate edge plus a missing one, and delayed records from an old capture. A creeping one-edge bias must fail the independent counter comparison.
- Extend the existing reference counter, monitor, Si5351 planner/device/engine, GPS input, calibration, clock-loop and scheduler tests. Cross-build ordinary and engineering images with pinned dependencies. Audit PIO allocation, SRAM execution, RAM/flash/stack use, IRQ latency, FIFO service and cleanup under simultaneous Wi-Fi, USB and logging traffic.
- For the changed calibration report, require both production source-pair recipes from WsprryPi's `.github/workflows/debian-non-hardware.yml`. Run `pico-network-management-pair` including network runtime, HTTPS management and control interop, and `pico-usb-management-pair` including the actual Pico USB driver, Pi client, contract and production pair browser tests. Verify five-second synthesizer readback, refusal of five-second timer reports, malformed spans and binding mismatches. Record both candidate SHAs, uncommitted deltas, commands and results. Software success cannot qualify RF.

### B. Si5351 counter and PPS bench, CLK0 off

Verify the module, reference, GP1 UART, GP3 PPS and GP7 loopback roles against the actual hardware. The previous Pico C serial was `1545B6EFBF78028C`. Identify the GPSDO, analyzer, probes, attenuation and reference path.

1. With CLK0 inhibited, isolate counter error using a calibrated, adjustable 10 MHz source and coherent PPS. Verify electrical levels and disconnect CLK2 before driving GP7 externally. If external injection requires a fixture, use an isolated engineering setup with matched pulse labels. No firmware bypass of reference or output checks is acceptable on the production path. Test zero and ±20, ±100 and ±500 ppb, sweeping relative phase within each condition. Allow up to 30 nonoverlapping five-second attempts and 180 s per condition. Check individual edge counts against an independent counter with known phase or a known-edge trace. At ±20 ppb a single count is the entire offset. Evaluate sign statistically across phase and require the expected offset within the declared bound, rather than demanding every reading have the same sign.
2. Remove the external drive before restoring CLK2. Compare separate matched stock 1 MHz and candidate 10 MHz runs on the same board with the actual receiver, an independent frequency observer and a common time record. Capture up to 180 s for each. Use 30 consecutive five-second opportunities on the candidate and reconstruct 10, 30 and 60 s windows from continuous data. Compare stock results only at supported spans. Never bridge clock interruptions. Any inability to establish PPS interval stability at the required nanosecond scale limits the claim to relative count consistency.
3. Run a final idle-only 900 s candidate capture with normal background load. Verify two counter wraps, uninterrupted PPS and continued updates past 60 seconds. Check no hidden PWM resets or stale measurement publication. Cap the complete bench at 2,520 s of acquisition excluding setup, with CLK0 off. Freeze estimator thresholds before independent RF testing. Reject unexplained count loss, excess uncertainty, unsafe handoff or degraded UTC discipline. A common-source test alone cannot qualify absolute accuracy.

### C. CLK2 bleed-through and switching

Hold board, CLK0 frequency, drive, supply, load, cabling, receiver gain, bandwidth, reference and temperature conditions fixed. Record the exact clock plan, PLLB frequency, pad drive, GP7 termination and probe loading for each case. Keep the loopback wire attached for the primary comparisons. Changing 1 MHz to 10 MHz also changes the synthesizer plan. Treat any difference as an effect of the complete configuration until isolated. Use a conducted, attenuated path. Verify receiver headroom and measure its floor with the DUT terminated. Check shared reference leakage, especially at 10 MHz, by isolating the external standard. Do not combine two driven outputs directly.

| Condition | Observation |
|---|---|
| CLK0 off, CLK2 off, then 1 MHz and 10 MHz active separately | Establish the idle floor and identify leakage into the CLK0 connector at the fundamental and harmonics |
| CLK0 on, loopback unconfigured | Establish carrier, noise and spur baseline |
| CLK0 on after normal 1 MHz and 10 MHz shutdown, separately | Compare residual lines, phase/frequency changes and turn-on transients against baseline |
| CLK0 on with CLK2 deliberately active | Optional engineering-only diagnostic with separate authorization and bounded load. Omit if not available. Never weaken the production interlock |

For each frequency plan, compare the normally disabled output with the same plan configured from cold with the driver held off and no preceding feedback burst. Keep the same PLLB configuration when feasible. Record driver, output mask and PLL state. This separates a switching transient from steady leakage. If the control cannot be realized, report the cause unresolved. A line at 10 MHz can also be the tenth harmonic of 1 MHz or the external reference itself.

Use simultaneous time-domain CLK2 and CLK0 observation to verify the last feedback edge precedes RF enable and the first resumed edge follows RF shutdown. Capture narrow IQ around the carrier plus a calibrated wide sweep for CLK2, harmonics and carrier offsets at multiples of the feedback frequency. Record RBW, detector, noise floor, overload checks and absolute and relative levels.

Predeclare a floor and minimum detectable change per frequency bin using same-condition repeats and instrument uncertainty. Reject overloaded captures and unresolved reference feedthrough. Use three balanced repeats per condition, initially on 20 m. Repeat on 10 m only after first-band review. Allow up to 12 s per observation. Per band budget three idle states and five transmitting states (unconfigured, two normal shutdowns and two cold controls).

The ceiling for two bands is 48 observations, 576 s of capture including at most 360 s of CLK0 tones. The optional simultaneous-output experiment is outside this budget.

A new repeatable line above the measured detection limit or an adverse change beyond measurement uncertainty requires investigation. Report an upper bound for undetected leakage. Register readback alone cannot establish isolation or emissions compliance.

### D. Matched WSPR trials for both engines

Use a verified 120 s cadence and independent Type 1 frames with no competing jobs. Confirm the actual saved schedule and eligibility, including expiry. A band list alone does not set the cadence. Predeclare temperature and supply ranges, warm-up, load, residual trim, receiver settings, launch tolerance, analysis bandwidth and a reference uncertainty budget. Record the exact nominal dial, center, per-symbol frequencies, actual synthesis and applied correction. Validate the analysis with blind known-offset and drifting WSPR captures before scoring the DUT. Use simultaneous calibrated reference differencing, account for sample-rate error, phase transitions, synthesizer rounding and estimator bias. Compare against the requested WSPR tones, not just the programmed registers.

Apply the [Pico RF qualification procedure](pico-rf-qualification.md) on a conducted, attenuated path. For GPIO, verify GP2 or the actual selected pin, drive, load, filtering and receiver headroom independently of the CLK0 chain. Use a qualified GPS/PPS source with independent time and RF observers. Verify that the selected frequency and realized output are admissible on the actual engine without bypassing frequency or filter guards. Log oscillator warm-up, supply, temperature proxy, engine activity and the actual PPS intervals. Keep unrelated hardware and settings fixed within each comparison. Do not infer improvement from comparing two different boards or engines.

Before GPIO RF, acquire up to 180 seconds of uninterrupted idle PPS observations. Confirm rolling estimates, clock binding and a full long window. Replay the exact current GPIO algorithm on recorded traces, including its 60-second reset. Perform the comparison offline to avoid changing target timing. Before Si5351 RF, require B and C to pass. For either engine, clear evidence between different clock configurations and reestablish fresh lock. Do not reuse calibration from the other engine.

| Run per engine | Frame cap | Direct GPIO evidence | Si5351 evidence |
|---|---:|---|---|
| 20 m pilot | 12 | Six consecutive frames each with the current timer estimator and rolling candidate. Both collect during RF. | Six consecutive candidate frames and six matched retained-correction controls with identical CLK2 duty. Use an engineering fixture for the control without overriding age limits. |
| 20 m idle | 3 | Run four opportunities with `20m 20m 0`. Track the transition from RF-loaded to idle estimates and back. | Same sequence. Confirm the intentional zero, continuous 60 s checkpoint and later rolling update. |
| Paired message | 2 | Demonstrate continued PPS learning without changing either frame's correction. | Verify no wait for a new calibration between the two frames. |
| Confirmation | 62 | After pilot review, 31 consecutive Type 1 frames on each of 20 m and 10 m. Score 30 successive decisions per band. | Same cadence and count, scoring 30 complete inter-frame refresh opportunities per band. |

Match the two pilot runs at the same starting temperature and lock state, preassign their order, and replay both policies on exactly the same input trace up to each decision time. Retain the initial frame in the RF totals. Separate physical measurements from counterfactual predictions. For both engines verify the adjacent Type 2/3 pair uses one correction and one rotation entry. The pilot is a screen. Do not proceed to confirmation on unexplained timing failures or an unresolved comparison.

Each engine has its own proposed ceiling of 79 WSPR frames (8,736.768 s nominal RF). Both together would total 158 frames (17,473.536 s), plus at most 360 s of CLK0 diagnostic tones in C. No new exposure is authorized by this plan. Count stock baselines against those ceilings. Record separate limits on wall time, tails, receiver use and powered idle time before starting. Do not extend a run to replace failures.

### E. Acceptance and release decision

Record every planned start, PPS opportunity, accepted and rejected pulse, reason, final-label delay, candidate window, selected generation, age, estimated uncertainty, correction, launch and cleanup times. Report timing margins at the applicable deadline. Keep measurement success, the estimate actually applied and slot success separate. Include startup, lost logs, holdovers, refusals, intentional zeros and missed slots. Missing evidence is inconclusive. The runs do not establish 24-hour reliability.

**Direct GPIO continuity.** For each confirmation band require 31 on-time frames and 30 new eligible timer results by the next selection, each including qualified PPS observations from the previous RF interval. With uninterrupted input after warm-up, require a rolling 60-second result at each qualified endpoint, including through the old reset boundary. Count expected PPS edges using an independent record. Reconcile delayed labels by pulse identity. Require a new endpoint and generation for each claimed refresh. A new measurement can round to the same correction value. Report retained selections separately. Require zero unexplained missing observations, capture overruns, refill faults or mid-job changes. Include start, middle, end and post-transmit drift. Never score GPIO against the CLK2 five-second deadline.

**Si5351 refresh.** Require 31 on-time frames and 30 newly qualified five-second measurements before handoff in each confirmation band. Measure RF-off to first usable edge, final-label delay and shutdown margin. A valid holdover can preserve continuity but cannot count as a fresh measurement. No CLK2 overlap or reproducible added emission above the established detection limit is acceptable.

**Shared RF criteria.** Require the planned starts within existing launch limits, no extra starts or waveform changes, and the exact expected external `wsprd` decode for supported message types. Report unsupported paired decoding separately. Verify the pair's clock and correction trace independently. Preserve the existing three-observation rule for mode qualification. A single pair or idle run demonstrates behavior only.

As a provisional HF target, require absolute mean error plus expanded measurement uncertainty at the declared coverage to stay within 50 ppb for each candidate frame (about 0.705 Hz at 14.0971 MHz and 1.406 Hz at 28.1261 MHz). Score symbol-aware five-second segments against the same limit, including an overlapping last five seconds ending at RF off. Report peak residual and within-frame drift. Preflight the achievable synthesis error and measurement resolution on each engine and band. An unresolvable target is inconclusive. Never relax limits after acquisition.

**Comparative benefit.** Report median, worst and nearest-rank 95th-percentile absolute error by run. Treat adjacent observations as correlated. For each engine compare its candidate with its own baseline and score the signal during the next frame against predictions available at LOAD. Correct the reconstructed oscillator error for the actual programmed trim and waveform quantization when scoring an alternative estimate. Never describe that replay as a second measured RF signal. In the idle trial compare the selected and newest short-window estimates at the same instant. Claim benefit only beyond combined uncertainty, with no unexplained worsening in drift or missed starts. A six-frame control cannot establish a tail improvement or a 10 m benefit. Keep production behavior pending a separately budgeted comparison if evidence is inconclusive.

**UTC and release.** Compare source age, phase residual, uncertainty, lost observations and independent UTC launch offset with baseline under matched GPS-only and GPS plus NTP conditions. Use replay for conditions outside the live budget and label that evidence separately. Record separate pass, fail or inconclusive decisions for acquisition continuity, measured accuracy, improvement over baseline, time discipline, and Si5351 isolation where applicable. A passing GPIO run establishes no Si5351 qualification or vice versa. Require each engine's own gates and shared regression checks before recommending promotion. A shared estimator defect blocks both. No result authorizes a new production image automatically.

Record raw IQ and traces, hashes, instrument settings, board and firmware identity, UTC times, environmental conditions, actual RF-on time and all exclusions. Stop on loss of reference lock, overload, unexpected output, uncertain shutdown or exhausted budget. Restore original firmware, settings, wiring, receiver and GPSDO state, verify idle output and report any unresolved restoration. Keep the existing production configuration if the candidate does not pass. Make no qualification claim for another oscillator, module, band or wiring arrangement without its own evidence.

## Time of Transmission relative to UTC

**Proposed goals under qualified GPS/PPS lock.** Measure the first symbol of every scheduled WSPR frame at the declared conducted RF output. Use the original scheduled UTC instant T, including its configured start offset. Positive error means late. Score each engine, band and output chain separately. The following figures are design goals. No existing capture establishes them.

| Engine | Initial absolute error | Stretch absolute error | Proposed maximum expanded measurement uncertainty, initial / stretch |
|---|---:|---:|---:|
| Direct GPIO | ±10 µs | ±1 µs | 2 µs / 0.2 µs |
| Si5351 | ±100 µs | ±10 µs | 20 µs / 2 µs |

The timing review covers Pico `fd22d0b1` with the local calibration candidate. Earlier host-anchored captures used 20 ms detection windows and an uncalibrated receiver delay. Use those only for coarse regression. CLK2 counts estimate oscillator rate. They cannot establish the phase of the transmitted signal relative to UTC. NTP-only operation and GPS holdover retain their current policies and are scored separately without a precision claim.

### 1. Establish the reference and baseline

1. Define the measurement plane at the loaded station output after the selected filter, gate and amplifier, if fitted. Also probe the GPIO pad or CLK0 upstream when possible to localize delay. Document the exact plane, load, attenuation, band, drive, cable lengths, receiver settings and temperature. A bare-board result applies only to that arrangement.
2. Capture a UTC-labelled independent reference PPS, the receiver PPS at the Pico input and conducted RF on a common acquisition timebase. Include the gate or I²C transaction on additional channels where available. Verify the reference epoch and lock, channel skew, trigger jitter, sampling interval, timebase error, cable and detector delays before and after each run. Use a split common edge to check channel skew and a characterized RF burst to check the complete detection path. Without an independently bounded UTC reference, report only PPS-relative latency.
3. Predeclare RF onset as the first upward crossing of 50% of the first symbol's settled envelope amplitude above the idle floor, sustained for at least three carrier cycles. Timestamp the original crossing. Use fixed gain, a fixed envelope algorithm and bandwidth, and a settled reference interval from 1 to 5 ms after T. Verify threshold sensitivity at 25% and 75%, noise margin, clipping, pre-trigger leakage and filter ringing. Reject ambiguous crossings. Retain pre-trigger data covering all possible early enable operations. Score any unauthorized emission separately even below the onset threshold.
4. Compute signed error as measured RF crossing minus independent UTC T, correcting only calibrated acquisition delays. Report receiver PPS offset from UTC, launch relative to the local PPS and downstream RF path delay separately. Keep station delay in the end-to-end score. Establish expanded uncertainty U at declared coverage, targeting 95%, including reference uncertainty, skew, timing resolution, detection bias and repeatability of instrument calibration. Account for correlations. Never subtract the average error of the confirmation run.
5. Establish a stock baseline before optimizing. Use bounded RAM traces keyed by boot, job, frame index and pulse sequence. Record scheduled UTC, clock model and uncertainty, raw target, PPS edge, accepted label, reference shutdown, ARM, final authorization, actual hardware command, first RF and cutoff. Drain outside launch and refill paths. Measure trace overhead with matched instrumented and uninstrumented trials or bound it before drawing conclusions.

### 2. Implement shared timing control

- Keep UTC authority in μChrony and the existing GPS pairing path. Use previously qualified pulses and UTC labels to predict the exact target pulse before ARM. Require a unique second assignment, stable polarity, known PPS offset, valid clock topology and agreement with the scheduled epoch. The RMC sentence for the launch edge arrives too late to trigger that frame. Reconcile it afterward and flag any mismatch. A late label must never move a start to the next pulse.
- Budget receiver-to-UTC phase error, capture or prediction error, raw clock drift to release, execution jitter, downstream delay and measurement uncertainty for each tier. Require the absolute residual bias plus bounded timing variation and U to fit the tier limit without double-counting shared terms. Propagate drift over the actual prediction horizon. At 1 ppm residual error, one second adds 1 µs. The prior 100 µs receiver and 100 µs capture allowances cannot support these goals by themselves. Measure or independently bound each term. A direct electrical trigger can bypass software timestamp quantization but still inherits receiver offset and release latency. Never lower configured uncertainties merely to pass.
- Preserve the existing scheduler, UTC launch window, hardware authorization, independent cutoff, STOP and inhibit semantics. Recompute the earlier handoff reserve with measured precision preparation costs. Sacrifice optional calibration time first. Freeze each frame's target identity and revalidate model generation, authority and hardware readiness before irreversible release. A pair keeps one frequency correction and receives a separate UTC target for each frame.
- Use a one-shot release restricted to the intended edge and a bounded time window. Require an inactive level before the active edge. Reject stale, missing, duplicate, spurious and wrong-second triggers. Disarm on cancellation, reset, clock conflict, resource loss or expiry, including when no edge arrives. Prove that a late pulse cannot revive an expired job. Keep ordinary scheduling when precision operation is unavailable before arming and ordinary policy permits. Once committed, never launch twice or silently retry on a later edge. An ordinary fallback cannot count as a precision success.

### 3. Direct GPIO implementation

1. Instrument `src/rf/stream_engine.cpp` and `src/rf/pico/pico_pio_dma.cpp`. The current path rounds to a microsecond boundary, waits in software, checks authorization and enables PIO. Its recorded boundary precedes state-machine enable. Measure alarm delivery, software delay, first emitted sample and first RF crossing separately.
2. For ±10 µs, complete filter selection, amplifier lead, DMA, FIFO and shift-register priming before the critical interval. Keep final safety checks effective. Bound interrupt latency under load and minimize work at release. Measure the first sample pattern and filter rise time on each band. Test this path before adding hardware complexity.
3. For ±1 µs, prototype a synchronized PIO one-shot using the existing PPS input and preloaded sample stream. Preserve the input mux, PWM capture and normalized polarity. Cycle-test synchronization, initial phase, FIFO behavior and the first output instruction. Keep the established sample cadence and symbol count. A bare PIO wait can fire on the wrong second or survive cancellation. Require an independently enforceable window and fail-safe output clamp before allowing RF. If the clock, receiver, clamp or output path cannot meet the budget, retain the last qualified tier.

### 4. Si5351 implementation

1. Instrument `src/rf/si5351_engine.cpp`, `src/rf/si5351_device.cpp` and `src/rf/pico/si5351_platform.cpp`. Measure worker wakeup, bus contention, CLK0 enable transaction, gate transition and RF onset. The current timestamp follows the enable write and precedes gate activation. Neither timestamp nor register readback proves connector onset.
2. For ±100 µs, finish tuning, lock verification, first-tone priming and chain setup early with output inhibited. Require verified CLK2 mask and driver power-down. Keep the final I²C transaction bounded and exclude competing bus work. Measure latency tails and reject late or failed operations using existing cleanup. Do not advance an unguarded enable ahead of T to compensate for average bus latency.
3. For ±10 µs, first assess the measured register-only path. If insufficient, evaluate deterministic PPS-timed release through an existing independently wired RF gate. Treat this as a separate hardware profile. Confirm fail-closed polarity, physical isolation, settling and cutoff on the actual chain. Internal CLK0 pre-enable is a separate engineering experiment requiring explicit authorization and an interlock review. Prohibit it on an ungated output. Verify CLK2 remains off throughout and repeat gate C for leakage and switching transients. If isolation or safe cancellation cannot be demonstrated, leave this tier unqualified. No board redesign is included.

### 5. Qualify timing with gates A–E

**Software first.** Extend gate A with deterministic clock and launch replay for both engines. Sweep PPS phase across arm and release boundaries, either polarity, late and missing labels, one-second misassociation, UTC corrections, timer wrap, lock loss, NTP disagreement, calibration overruns, STOP at each transition, DMA starvation, bus errors and failed gate readback. Verify no early or duplicate output, no release after abort, correct paired-frame epochs, unchanged first symbol, frame duration, cleanup and slot rotation. Assemble and cycle-test any new PIO program and check ordinary and engineering image resources. Test the authority and cutoff races on the bench with RF physically inhibited before conducted operation.

**Finite conducted campaign.** Reuse gate D starts only when the timing and frequency comparisons have compatible controls. Change one variable at a time. Use pilot data to characterize fixed delays and freeze any compensation before confirmation. When changes would confound a comparison, require a separately budgeted matched trial. No extra frames, tones or simultaneous outputs are authorized here. Keep the consecutive Type 1 confirmation runs intact. Use compatible pilots or separately budgeted trials to cover cold and warm operation, idle restart, consecutive slots, intentional zeros, paired frames, GPS alone and GPS with NTP, plus normal network, logging and flash activity. Record untested conditions explicitly. Keep B and C mandatory for the Si5351 candidate.

**Decision per tier.** Use all 31 consecutive confirmation starts on each of 20 m and 10 m for each engine, including the first start. This scores 124 starts within the existing 158-frame ceiling across both engines. Require valid reference evidence, U within the table limit and `abs(signed error) + U ≤ tier limit` for every start. Require zero unexpected emissions, missed eligible starts, duplicate starts, unauthorized early launches or fallback launches in confirmation. Existing frequency, waveform, decode and safety gates still apply. A deliberate fault-injection refusal belongs in a separate safety trial. Record every attempt and never replace a failure. Missing or insufficiently precise evidence is inconclusive.

Report signed bias, spread, median, nearest-rank 95th percentile and worst absolute error, with individual outliers, uncertainty and raw capture links. Separate measured accuracy from improvement over baseline. A stretch claim requires its own qualifying hardware configuration and evidence. The same captures can support both tiers if all criteria were fixed in advance and the tighter uncertainty requirement was met. A changed trigger, gate, delay setting or RF chain requires fresh affected qualification. Publish no general UTC guarantee from a finite run. Preserve the restoration and release rules above.
