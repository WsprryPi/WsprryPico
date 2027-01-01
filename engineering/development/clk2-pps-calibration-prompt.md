# Implementation prompt for GPS/PPS RF calibration on WsprryPico

## Assignment

Implement and test the [direct GPIO and Si5351 calibration plan](clk2-pps-calibration-plan.md) for standalone Pico 2 W WSPR. Improve frequency accuracy at the next eligible transmission while preserving every otherwise eligible start. Deliver a reviewable engineering candidate, deterministic tests and an evidence report. Preserve production behavior pending qualification and explicit release authorization.

Read the entire linked plan before editing. Its measurement definitions, exclusions, timing equations, failure policy, test matrices, exposure ceilings and gates A–E are part of this assignment. Keep the plan available with this prompt. If the plan is absent from the checkout, obtain the intended copy before proceeding. Resolve discrepancies against current source and repository instructions. Report any incompatible requirement before changing behavior that depends on it.

## Establish scope and evidence

1. Read applicable AGENTS.md files, README.md, CONTRACT.md, engineering/architecture.md, [development instructions](README.md), [GPS/PPS discipline](gps-pps.md), [Si5351 operation](si5351.md) and [RF qualification procedure](pico-rf-qualification.md). Record both repositories' paths, branches, HEADs and local changes. Compare with the plan's reviewed revisions and identify relevant drift. Preserve existing work, including local test fixture edits.
2. Trace the actual path from PPS capture and RMC association through clock admission, estimation, first LOAD, reservation, ARM, RF start, cleanup and reporting. Inspect producers and companion consumers before changing the contract. Map each gate to a test or capture and its pass criterion. Establish baseline results and distinguish inherited failures.
3. Limit Pico changes to the two measurement paths, shared estimator, necessary RF ownership and scheduling, reporting, tests and directly affected documentation. Limit companion work to required WsprryPi contract consumers, assets, tests and documentation under the user's authorization for that repository. If that authority is missing, continue independent Pico work and flag the paired change as blocked. Keep incompatible reporting disabled.
4. Preserve current operator controls, manual trim, pins, supported modes, frequency rotation, zero slots, eligibility, expiry, paired messages, UTC policy and safety interlocks. No new settings, hardware wiring requirement for GPIO, retuning during RF, extra idle slots, unrelated UI work, CW scheduling changes, general clock redesign or dependency upgrades. Do not stage, commit, push, deploy or publish on this prompt's authority.

## Implement in this order

### 1. Baseline and shared estimator

Instrument bounded traces outside timing-critical paths. Replay identical independently generated inputs against the current and candidate algorithms. Start in observation-only mode. Keep ordinary builds on the existing path and isolate candidate activation to engineering builds using repository conventions.

In src/time/gps_calibration.{hpp,cpp} separate timer and edge-count acquisition from a shared bounded evaluator. Use independent 61-endpoint histories. Bind evidence to boot, oscillator, configuration, capture epoch and pulse sequence. Validate each interval, units, polarity, continuity, overflow and unique UTC association. Distinguish PPS validity, UTC source selection and RF admission. Break affected partial histories on loss or ambiguity. Never splice captures or redate retained results.

Compute signed ppb against the expected elapsed units, positive for a fast oscillator. Use wide intermediates, round once and bound uncertainty outward. Implement every collect, admit, rank, apply and trace rule in the plan. Compare eligible candidates and the retained estimate at one raw decision time. Charge endpoint uncertainty, within-window drift and holdover once each. Reject inconsistent evidence, withhold disputed corrections and break equal scores by newest endpoint then longest span. Keep unverified drift models observational. Separate training from qualification.

At first LOAD use a coherent snapshot in src/standalone/frequency_policy_engine.cpp. Respect the active engine, its automatic flag, manual-only behavior and existing refusal policy. Compose its residual once and prove correction direction at the generated output. Revalidate on concurrent invalidation. Refuse automatic operation with no admissible correction. Commit the snapshot only on successful preparation and clear it on release without erasing live history. Freeze the effective value through cleanup and both halves of a pair. Keep learning independently. Record observation, rejection, selection and actual applied correction separately with joinable job and source identifiers.

### 2. Direct GPIO first

Verify the raw TIMER0, XOSC, PLL and RF sample-clock relationship in src/standalone/pico/main.cpp. Invalidate calibration on loss of that relationship. Use existing raw GPS PPS timestamps through idle, preparation, transmission and cleanup. Evaluate 10, 30 and 60 complete seconds on each qualified pulse without periodic resets. Preserve the existing μChrony observation stream. Add no loopback, PIO resource, scheduler wait or live clock adjustment. Compare against the actual growing 10–60 second estimator including resets. Demonstrate that observations during RF are available to the next decision without disturbing DMA, symbol timing or IRQ service.

### 3. Si5351 acquisition and isolation

Implement the plan's separate PLLB feedback calculation in src/rf/si5351_plan.cpp. Evaluate 880 MHz divided by 88 at 2 mA for both references, independent of RF trim. Verify actual planned rate, register legality, lock, PLLA independence and high-band behavior. Audit all 10 MHz consumers. Preserve the stock comparison path.

Dynamically claim PIO resources for a synchronized input-only GP7 observer and configured PPS pin. Preserve existing mux, IRQ and GPS capture. Prove every assembled counting path at the actual system clock. Count through snapshots, handle decrementing counter wraps, detect missing or stalled input and FIFO loss, and release resources on every exit. Bind snapshots uniquely using epoch, ordinal and raw arrival bounds. Require six qualified edges for five seconds. Use actual planned frequency and complete elapsed GPS seconds without IRQ-time normalization.

Require boot-active Si5351 automatic correction, enabled loopback, qualified GPS/PPS and permission for background reference operation. Respect inhibits, maintenance and pending claims even with a disabled schedule. Under one RF owner, acquire opportunistically after confirmed cleanup or eligible idle startup. Publish rolling 5, 10, 30 and 60 second checkpoints without restarting. Preserve the ordinary trusted-reference measurement, its independent lifetime and existing windows. Never feed GPS-derived RF corrections into μChrony as an independent reference. Keep GPS, PPS, NTP and browser UTC roles intact.

### 4. Protect deadlines and output ownership

Implement the plan's bounded deferral only for eligible independent Si5351 WSPR work before CLAIM, reservation or rotation consumption. Treat the 9.408 s gap, 408 ms startup margin and T−2.5 s handoff as provisional. Derive the actual reserve from the plan's A, B, L and M equation. Include worst-case cleanup, settling, complete RMC receipt, validation, shutdown and acknowledgement. Reserve shutdown time even if PPS never arrives. Without proven slack bypass deferral. Schedule or clock changes may only move the stop deadline earlier within an attempt. Never revive a cancelled attempt or infer ownership from Idle status alone. Recheck eligibility and deadlines on changes and before reservation. Never wait for a missed edge at the expense of launch.

Use a reference-only hold in reference_monitor.cpp and si5351_engine.cpp. Engine-wide suspension blocks prepare and ARM. Bind acknowledgements to the intent and generation, reject stale replies and unwind on refusal or cancellation. Seal the last endpoint, inhibit monitor restart and verify CLK2 disable and driver power-down before CLK0 priming. Refuse RF on unknown output state. Handle cancellation, faults, competing work and recovery through the existing owner. Allow a sealed endpoint to await its matching RMC only until the decision deadline. Discard partial windows and reject pending results on timeout, generation conflict or uncertain shutdown. Age results from the last PPS. Restart with empty CLK2 history after cleanup. Use only still-qualified retained evidence under existing policy. Preserve pair timing and release the hold only when safe.

### 5. Coordinate reporting and integration

Before exposing a changed report, update the current Pico and Pi contract together. Permit exactly five seconds only for qualified PIO synthesizer_calibration. Preserve valid 10–60 second reports and the existing timer_calibration and reference_measurement minima. Keep the current control major and closed validation. Audit policy checks, schemas, descriptors, negotiation, serialization, runtime consumers, both UIs, generated assets, fixtures and documentation. Test invalid spans, identities, versions and malformed documents before mutation. Keep transport and storage independent.

Run all gate A cases, including timing boundaries, clock faults, wrap, contention, source disagreement and recovery. Assemble and cycle-test actual PIO, cross-build ordinary and engineering images, check resource margins and run affected host, browser, documentation and contract checks. Use the checked-in WsprryPi .github/workflows/debian-non-hardware.yml recipes for both pico-network-management-pair and pico-usb-management-pair against the exact candidate trees and pinned dependencies. Require all subtests named in gate A and AGENTS.md. Record actual commands, results and source identities. Treat either missing or failed suite as unresolved.

## Qualify and decide

Default to hardware-free work. This prompt grants no hardware access, installation, RF time or station changes. With applicable user authorization and a finite approved budget, follow the plan's setup, same-board installer, restoration and stop rules. Count aborted attempts. Never extend a ceiling to replace failures. Record unavailable evidence as pending.

- After A, qualify GPIO independently. For Si5351 require B counter validation and C conducted bleed-through and switching measurements before candidate correction controls RF. Keep CLK0 inhibited in B. Preserve production exclusion of simultaneous outputs. Omit the optional simultaneous diagnostic without separate authorization and budget.
- Execute D exactly as budgeted per engine. Compare matched controls, intentional idle, paired messages and consecutive starts on both confirmation bands. Log all attempts and failures. Keep independent RF measurements distinct from replay. Use exact external decodes and the plan's waveform, UTC, drift, segment and uncertainty checks.
- Apply E independently per engine. Require 31 on-time frames and 30 fresh results per confirmation band under the engine-specific rules. For GPIO require each refresh to include prior RF observations and verify continuous rolling updates after warm-up. For Si5351 require a newly qualified five-second result before each handoff. Retained estimates cannot count as refreshes. Score the provisional 50 ppb target separately from admission and comparative improvement. Preserve inconclusive outcomes when resolution or controls are insufficient. A shared defect blocks both engines.

## Review and handoff

Perform a full adversarial review against the plan and actual diff. Try to invalidate the results with stale or cross-bound evidence, delayed labels, sign errors, double trim, timer resets, races at ownership boundaries, lost pulses, resource starvation, hidden CLK2 restart and misleading success counters. Fix in-scope defects, rerun affected checks and repeat the full review until no actionable issues remain. Keep unresolved dependencies and unperformed qualification visible.

Report changed files and behavior, both revisions and local deltas, commands and results, evidence locations, remaining blockers, restoration state and final Git status. Give separate verdicts for continuity, accuracy, comparative benefit, UTC discipline and applicable isolation. Distinguish software readiness from physical qualification and release. Stop without committing or pushing.
