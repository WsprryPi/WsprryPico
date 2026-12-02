# μChrony

μChrony is an original MIT-licensed, bounded NTP client and virtual UTC clock for
microcontrollers. Its implementation follows documented Chrony clock-discipline
rules. Chrony source is not copied, translated, vendored or linked into this
library or the Pico firmware. The adjacent [license](LICENSE.md) permits reuse
independently of WsprryPico.

Software comparisons exercise source statistics, packet admission, phase steering,
selection, source-to-clock feedback and adaptive histories against external
Chrony 4.9 and independently known synthetic error. The bounded profile can
differ in startup selection, transient frequency, history and skew. Complete
daemon equivalence, physical UTC/RF accuracy and exhaustive worst-case callback
latency are unqualified. See the [reference harness](../../tests/reference/README.md)
for reproducible comparisons and the [measurement boundaries](../../engineering/development/microchrony-independent-measurement.md)
for physical reference requirements.

## Integration

Use `add_subdirectory(path/to/microchrony)` and link the `microchrony` target, or
compile `microchrony.cpp` with its adjacent header. C++20 is required. No Pico
SDK, operating system, socket, filesystem, heap allocation or other project
module is required. All state has fixed capacity: four sources with up to 64
original measurements each. One application thread owns an engine; its raw
nanosecond clock must remain monotonic. Construct a fresh engine after a raw
clock reset. `reset()` clears source cohorts while retaining the virtual clock
and learned frequency for an ordinary network change.

Configure distinct nonzero endpoint identities. Call `request()` when polling
is possible, send its 48 bytes, and deliver replies through `receive()` with the
original receive timestamp. The caller supplies an unpredictable 64-bit token
and validates source address/port. `cancel()` retires an unsent request. A late
callback is included in measured delay; no timestamp is backdated to hide it.
Repeated reads of `tracking()` never create a sample or refresh source age.

`tracking()` returns the virtual UTC, actual mapping rate, frequency correction,
remaining phase correction, skew, root metrics, source timestamp and synchronization.
The frequency sign is UTC seconds per raw second minus one: a raw clock running
fast needs a negative correction. Phase is slewed after the initial UTC epoch
is established. A saved frequency is only a provisional seed; it cannot restore
UTC, synchronization, source history or freshness after a cold boot.

`readiness()` separates synchronization, remaining correction, frequency skew
and a caller-selected error limit. Its default checks mirror the intent of
`chronyc waitsync`: normal synchronization, at most 10 ms remaining correction
and at most 1 ppm skew. Such statistical confidence is conditional on the
source and network. It is not an independent measurement of absolute UTC or an
RF-clock calibration.

## Rules and profile

The engine correlates NTPv3/v4 basic server replies, unfolds the NTP era, handles
RATE backoff and source denial, rejects unusable sources, filters excessive
network delay, fits weighted clock frequency, checks residual runs, and combines
agreeing sources. Frequency-fit weights use local peer-delay variation rather
than upstream root distance. A separate partial regression learns delay
asymmetry only after ten strong same-sign observations; weak correlation alone
cannot immediately alter the point estimate. Regression covariance includes
the delay coefficient, and public bounds cover the identifiable alternative
when its correction is withheld. Combined uncertainty covers
the actual combined center without assuming source independence. Phase and
frequency corrections are separate. Loss and rejection never rejuvenate a
retained fit. Source loss can leave a projected UTC while synchronization is
withdrawn. Source changes use accumulated quality scores and reselect distance;
repeated status reads do not vote or steer the clock. Only a new selected-source
fit or a changed reference updates clock discipline.

Delay-deviation classification uses the preceding fit and becomes available
with six retained observations; three observations can still establish the
initial UTC fit. Half the extra round-trip delay is compared with ten times
the normalized weighted residual deviation plus elapsed frequency/stability
uncertainty. An innovation too large to be explained by that queue reaches
the estimator and its existing uncertainty gates. Public joint covariance and
identifiable path-bias coverage remain separate from the conditional statistics
used by this classifier. A repeated server transmit timestamp is not a new
observation, even with a new request nonce.

Original timestamp/wire observations remain in the bounded 64-record history
when the active regression shortens. A compact predecessor horizon extends the
balanced-sign residual-runs test with the same learned path term. The horizon
ages before each new observation and never exceeds 127 tested points. Only
quantization-limited fits treat residuals below timestamp precision as ties.
The runs critical count is calculated from the two-decimal 1.65 lower-tail
normal quantile. This preserves the reference's discrete rounding, including
the 54-observation boundary, without including an upstream table.
Phase combines by inverse source distance; frequency combines by inverse
frequency variance. Disagreement and estimate age enter phase-controller error.
Controller statistical error remains separate from conservative public bounds.
Conditional regression errors weight the controller; full joint covariance and
path ambiguity still govern qualification. Each retained candidate path ages
from its own measurement timestamp before ranking and combination weighting.
The engine uses four 64-sample NTP histories and one compact 16-sample UTC reference-clock history within a 36 KiB static budget. No second estimator or servo is allocated.
Frequency combination gives a new equally precise fit three times the previous
estimate's weight and expands tracking error on disagreement. The controller's
error state is separate from the conservative reported bound, which still
covers the new fit and displacement of the applied frequency from its center.

The portable defaults follow the documented Chrony defaults for the implemented
options. WsprryPico selects the explicit profile equivalent to `minpoll 6
maxpoll 6`, `maxdrift 100` and `maxclockerror 50`. This retains its existing
90-second job-age contract, ±100 ppm oscillator range and conservative 50 ppm
holdover allowance. A rejected selected-source response can still cross that
90-second limit before the next normal poll; an unrelated combined-peer reply
does not refresh the evidence used for the last clock update. Other engine
settings retain their defaults, including
`iburst`, maximum delay/distance 3 seconds, delay-deviation ratio 10,
`polltarget 8`, `minsamples 6`, `maxsamples 64`, `maxupdateskew 1000`,
`maxslewrate 83333.333`, and `corrtimeratio 3`. These are configuration choices,
not alternate NTP estimators. The bounded profile withdraws a source after
eight consecutive unanswered requests, rather than retaining an unreachable
association for the Unix daemon default lifetime.

WsprryPico pairs GPS UTC with the captured PPS edge and passes each qualified observation to `Engine::observe_reference()` for UTC discipline. RF carrier correction separately uses either the saved manual PPM setting or a PPS-derived oscillator correction with manual residual trim. The [GPS/PPS guide](../../engineering/development/gps-pps.md) describes observation pairing and calibration. The [UTC/RF contract](../../engineering/development/clock-discipline.md) covers RF correction policy, legacy diagnostics, and the retired Pico-to-Pi pulse measurement path.

Supported scope is a bounded IPv4 basic client with a virtual UTC clock and an optional reference-clock input. It does not implement NTS/MAC authentication, NTP server/peer modes, interleaved or extension-field modes, Unix kernel control, hardware reference-clock drivers, or RTC tracking. Pending leap indicators are exposed to the application; leap-second execution is not yet a demonstrated Chrony-equivalent behavior. The Pico job policy excludes jobs near announced leap transitions. Exhaustive worst-case latency, long-term clock behavior and physical RF accuracy remain unqualified.

## Validation

The deterministic engine tests are in `tests/microchrony_tests.cpp`; integration,
manual correction, persistence, source age, clock arbitration and alarm mapping
are in `tests/ntp_work_tests.cpp`. The causal replay compares phase damping alone
with frequency correction using only preceding observations. Future truth is
used solely to score holdouts. Exact rational arithmetic checks both segments
of a finite slew, including inverse alarm rounding.

The separate [reference harness](../../tests/reference/README.md) links only to
a privately built, unmodified Chrony 4.9 tree. Its GPL reference executable is
never linked into firmware or included in an MIT deliverable. Differential
output records disagreement as well as agreement; passing a selected numerical
check is not a certificate for the whole Chrony daemon.

The WsprryPico transport adapter additionally exposes `NTP PACKETS <cursor>`
over USB Console. This is outside the portable engine and compact UI status.
Its 32-record ring retains accepted and rejected known-association deliveries,
original request/receive timing, source identity/epoch, request token, actual
datagram length and the first 48 offered bytes. Overwrite and truncation are
explicit. Unknown-address/port datagrams discarded by transport are outside
this log's scope. The [reference guide](../../tests/reference/README.md#offered-packet-diagnostics)
defines collection and visibility; this diagnostic never supplies time or
changes a clock/RF gate.

The governing references are the official [Chrony 4.9 configuration
manual](https://chrony-project.org/doc/4.9/chrony.conf.html), [chronyc
manual](https://chrony-project.org/doc/4.9/chronyc.html), and the
[NTPv4 specification](https://www.rfc-editor.org/rfc/rfc5905.html).

## Independent bounded frequency input

`FrequencyReference` carries the original raw sample time, expiry, plan generation, rate in ppb and uncertainty. It is a frequency-only observation into the existing virtual-clock model, not an NTP packet or UTC epoch. The engine preserves phase before changing rate, rejects duplicate/stale/future observations, compares independent network and reference rate intervals, and retains disagreement through source loss. Expiry keeps the last learned rate center with conservative holdover and the original UTC-source age. Explicit policy removal has a separate operation; provisional persisted seeds cannot overwrite observed reference or conflict metadata. The Pico adapter supplies this input only for explicitly trusted Si5351 loopback settings. It does not change raw hardware clocks or RF correction.

## Independent frequency reference

A timestamped `FrequencyReference` supplies rate evidence only. It has no UTC epoch, authentication, leap or source-age authority. Reference and NTP fit uncertainties are compared on the same basis; a worse reference does not replace a better network fit. The timer-drift allowance is separately added to the frequency-estimate error for elapsed phase-error growth and `Tracking::rate_error_bound_ppb`. `Tracking::skew_ppb` remains estimator quality; callers importing the clock model must use the complete error bound for future projection. Differences between independent sources also include the timer allowance for their different averaging windows.

Capture expiry retains the learned rate center and grows phase uncertainty. It does not erase accumulated error or rejuvenate a UTC observation. Explicit trust removal continuously restores the independent network-rate estimate, or nominal rate if none exists. The sample/generation watermark survives removal, so an old capture cannot become fresh evidence by cycling the policy. A new engine after restart has neither UTC nor reference freshness; persisted rate seeds remain provisional.

The reference-clock input accepts observations at most three seconds old, covering a late serial sentence's completion and bounded application draining. The original electrical-edge timestamp remains the source age; arrival or repeated reads do not renew it.
