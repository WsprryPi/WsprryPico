# LPF and band selector

A member can select an external filter bank through direct GPIO or one PCF8574 or PCF8574A. Required selection resolves a single path for the entire job. A new member uses fixed/manual filtering and allocates no filter GPIO.

## Settings and ownership

The saved settings identify one backend and an independent fixed/manual or required policy. Release and settling each default to 20 ms and accept 0–250 whole ms. Fixed/manual GPIO stays inactive. Fixed/manual I²C commands the configured idle byte at startup and holds it between jobs.

For GPIO, at most five selectors and ten ranges are accepted. Each selector has an integer ID from 1 through 5, a unique GP number, a name, and explicit `active_high` polarity. IDs, selector names, and pins cannot repeat. Names contain 1–16 ASCII letters, numbers, spaces, `/`, `_`, or `-`, with no leading or trailing space. Range names are unique. Ranges refer to an existing selector ID and contain whole-Hz `low_hz` and `high_hz` from 1 through 1,000,000,000 inclusive. Low must not exceed high. Names are labels, not band lookup rules. Multiple ranges may share one selector. Ranges belonging to different selectors must not overlap, including their endpoints.

Eligible outputs are GP0–GP22 and GP26–GP28. Each selector owns its GP once, independently of the number of ranges referring to it. Allocation is exclusive against RF, button, amplifier enable, external indicator, and both saved I²C pins. Firmware validates the whole model against the other roles before persistence and again during loading and adapter initialization. The older bare `PinPlan.lpf_gps` array remains operationally rejected: it cannot describe coverage, polarity, or timing and grants no selector execution authority.

The I²C backend stores eight channel labels and up to sixteen uniquely named whole-Hz ranges. Each range retains independently nullable Simple and Binary assignments. Simple channel 1 selects bit 0 and channel 8 selects bit 7. Binary accepts 0–255. Overlapping assigned ranges must agree in each mode, including at equal endpoints. Every outgoing byte is the logical value XOR the inversion mask.

## Complete-job admission

`rf::FilterCoverage` intersects the selectors covering every RF-on event. Both its requested nominal frequency and its programmed NCO frequency must fall within declared ranges for the same physical selector. Nominal endpoints are inclusive; programmed values must be strictly inside the whole-Hz endpoints, providing a conservative 1 nHz guard around rounded realization. Declare enough usable coverage for correction, modulation shifts, and quantization. Several disjoint ranges on one selector can cover different events; separate selectors cannot be combined inside one job.

`StreamEngine` prepares the actual NCO plan and freezes the selector before ARM. `FrequencyPolicyEngine` applies the same coverage rule around every engine, including the inhibited simulator, using immutable boot settings. Native engine limits and amateur/experimental frequency permissions remain separate checks. WSPR tones, FSKCW/DFCW shifts, arbitrary accepted event frequencies, and manual correction all enter this complete-job boundary.

## Local sequence and cleanup

Direct GPIO startup loads each inactive latch before enabling output direction and checks function, direction, and level. An I²C boot confirms RF and requested PTT inactivity before the expander idle command. With a Si5351, startup writes and reads back clock shutdown even on separate buses. The RF worker owns all later bus traffic. Inhibited firmware refuses an expander-dependent boot without opening the physical selector.

The RP2350 controller serializes clock and expander transactions at 100 kHz. A PCF8574 command consists of one byte followed by STOP. Each transaction must complete within 5 ms and the enclosing deadline. A configured intermediate byte starts the release dwell at acknowledgement. Without an intermediate command, release starts from known idle. Target acknowledgement starts settling. Required I²C selection budgets release + settling + 11 ms, or 51 ms by default and 511 ms at maximum. GPIO and fixed/manual selection retain their existing admission timings.

The selected pattern remains stable through keyed gaps and normal amplifier tail. The direct engine acknowledges RF-off within 100 µs of waveform completion. The worker retains ownership until independent RF and PTT inactivity and the idle command have been confirmed. A stop bypasses normal tail. Cleanup is bounded by the earlier of the caller deadline and 100 ms from entry. Current receipts are generation-bound. Bus loss latches a fault, and a controller can reopen once per fault episode for bounded quiescence.

## Management and persistence

The current `Wsprry-Control/1` registry advertises the stable `filter-selector` resource at `/api/control/v1/filter-selector`. Its descriptor, settings, and readback are defined in [the canonical schema](../protocol/control-1.schema.json). Capabilities retain their bounded response budget; no independently versioned selector or public-read projection is selected.

GET returns saved and boot-active settings, restart state, member identity, pin reservations, and separate RF, cleanup, and selector observations. GPIO runtime carries the active selector ID. I²C runtime carries idle, intermediate, selected, or unknown stage, nullable logical byte, last acknowledged physical byte, and the fault latch. The stage distinguishes a selected byte equal to idle. A previous acknowledgement can outlive current knowledge.

PUT contains the current contract, resource schema, member/boot target, and the complete settings. The current configuration ETag is required. The selector settings limit is 2,816 bytes, the PUT limit is 3,072 bytes, and the GET limit is 8,192 bytes. Changes enter the journal while idle. Effective changes latch restart-required even when a later save restores the original settings.

Expander settings use compact tuples in the private standalone-state/5 record. Direct GPIO uses the existing standalone-state/4 representation. Empty fixed/manual settings use the established default encoding. The combined journal payload remains 1,984 bytes. Normal startup reads supported older records without rewriting them. Before downgrade, save empty fixed/manual GPIO settings with supporting firmware, restart, and confirm the default boot-active configuration and inactive output.

Pico browser, authenticated network/Consumer-Radio, and USB management all reach the same handler. WsprryPi validates the descriptor, resource shape, carrier/profile, identity, boot, revision, limits, and confirmed readback before treating a save as successful. Its selected-member resource is `/api/control/v1/member/filter-selector`; native Pi Band GPIO and frequency-suffix behavior remain separate. Unsupported peers refuse explicitly without retrying a different carrier. UI drafts survive reads, errors, and context changes; an uncertain save requires readback before another explicit save.

The 16-range storage fixture uses GP2 RF, GP4/GP5 I²C, eight 16-character channel labels, sixteen 16-character range names, and both assignments in each row. It includes W1AW/FN31 at 10 dBm, a 16-character SSID, a 63-character passphrase, the default NTP host, and a 600-second WSPR recurrence with station scheduling disabled. The public settings occupy 1,794 bytes. The complete stored object occupies 1,584 bytes.

| Change to that fixture | Aggregate bytes | Journal result |
| --- | ---: | --- |
| Add GPS | 1,606 | Saved |
| Add gray-line scheduling | 1,869 | Saved |
| Use a shared Si5351 bus | 1,933 | Saved |
| Add a keyed-message recurrence | 1,989 | Refused |
| Combine shared clock, GPS, gray-line, and eight WSPR schedule rows | 2,491 | Refused |

A capacity refusal reports the required size and the 1,984-byte limit. If the journal cannot reserve write and verification buffers, the request reports a precommit workspace refusal. Both refusals preserve flash contents and the previous revision.

## Wiring and operation

Use 3.3 V bus pull-ups and suitable relay power, logic drivers, and independent external transmit inhibition. The expander powers up weak-high. A pull-up fitted to a 5 V relay module can expose the Pico to excessive voltage. Verify the actual wiring, polarity, startup levels, mapping, and dwell with RF disabled. ACK establishes byte delivery only. See the [PCF8574 datasheet](https://www.ti.com/lit/ds/symlink/pcf8574.pdf) and [PCF8574A datasheet](https://www.ti.com/lit/ds/scps069h/scps069h.pdf).

Use **LPF / band selector** under Pico **Station Control → Radio pins**, or the selected member's hardware controls in WsprryPi Fleet. Read the saved selectors and choose the control method. For GPIO, assign a pin and polarity to each output. For I²C, select the wired bus pair, chip variant, and address, then enter the inversion mask and an explicit idle byte. Idle can energize outputs. Assign verified frequency intervals to Simple channels or Binary bytes. The editor retains the other mode’s assignments. Set release and settling for the actual driver/bank, choose the required policy, save while idle, explicitly restart, and read saved/active state again. Keep fixed/manual filtering when automatic selection is unnecessary. Declared coverage does not verify attenuation, insertion loss, power handling, emissions, or suitability for an antenna.

## Validation and applicability

Registered `filter_selector`, `filter_selector_schema`, and `filter_selector_browser` tests cover closed settings, pin ownership, shared selectors, complete-job nominal/programmed coverage, boot-frozen state, journal failure, identity/revision refusals, A/B/A inhibition, and cleanup under multiple failures. Both production network and USB source-pair suites cover readback, changed limits, malformed documents, and preservation through ordinary saves. The opt-in `operator_cleanup_browser.mjs --filter-ui-only` workflow exercises the shipped editor through the production HTTP/crypto fixture; its driver and output arguments are documented in the [development guide](README.md).

Recorded software acceptance uses candidate changes over Pico `e2fa85e55193e2ce051629ac1787f69600620666` plus documentation revision `d8eec8167c88279835d7d9b61c03055483f42593`, and Pi `e8d10e11c155cfbb4f441e39ae2e42f5f7e08915`, with MbedTLS `0bebf8b8c7f07abe3571ded48a11aa907a1ffb20`. These are edited candidate sources, not clean baseline-revision results. Normal and inhibited Pico 2 W images cross-link with the pinned SDK/toolchain and existing flash, stack, heap, and USB audits. No selector bank, relay timing, filter response, or additional GPIO/RF campaign is qualified by those checks. Physical applicability requires the actual driver, bank, and assembled RF path; amplifier GPIO observations do not establish selector contact timing.
