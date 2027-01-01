# Shared transmitter control contract

The shared logical API uses `/api/control/v1` and the contract identifier `Wsprry-Control/1`. Resource types have stable `schema` discriminators under that contract; application, station, hardware, progress, and settings updates do not negotiate independent schema generations. Superseded `/api/v1` control routes and historical views are unsupported.

WsprryPico owns the contract definitions, and WsprryPi consumes the same current contract. Firmware versions identify builds. Select capabilities and resource schemas from the current device descriptor.

## Resource model

Capabilities describe implemented features, current availability, selected management carrier, and bounded policy values. Known resource documents are closed objects: missing or extra fields, duplicate keys, wrong types, unsupported units, and inconsistent advertisement/readback are rejected. Unknown optional feature identifiers grant no authority and can be left unused only at explicitly defined extension points.

Application state distinguishes saved configuration, applied station state, immutable boot-active hardware, pending restart, and live observations. Saved drafts are non-runnable. Saving a draft does not apply settings, enable a schedule, or establish transmitter readiness. Application requires an explicit saved revision and domain.

Hardware includes current pin roles, amplifier-enable pin and polarity, GPIO drive, and their saved/active observations. Amplifier timing and filter settings retain their authoritative domain resources. Manual RF correction, standalone frequency, NTP timeout, and profile-owned settings retain their own storage and application rules; a configuration projection must not report invented defaults in place of those authoritative values.

The application representation binds the selected device and boot and composes station, hardware, recurrence, capabilities, and WSPR planning observations. Station supports Type 1/2/3 planning. Pi validates the target, complete pin roles, GPIO exclusivity, returned capabilities, and revisions before writes. Native Pi GPIO controls retain their separate platform authority. The [member/controller contract](transmitter-application-contract.md) describes the execution and recurrence boundaries.

## Pi client route authority

The producer route registry describes Pico browser/API operations. It does not grant every operation to every companion client. The authoritative `client_routes` metadata defines the Pi management subset and a separate consumer-session scope for logout. Pi network and Consumer-Radio clients enforce the generated scopes before transport access. Raw job administration, restart, hostname, password, and commissioning endpoints are outside the Pi management scope. Dedicated job, profile, and session paths retain their own authority. Every scoped route must be a bounded, unique member of the producer registry for the same HTTP method.

## Updates and revisions

For `schedules/stop`, send the current target and revision. The value `stop: true` requests immediate cancellation. The value `stop: "after_current"` inhibits subsequent starts while the accepted plan finishes. A response containing `disable_pending: true` means permission has not been durably cleared. Keep power connected and read the resource again. Only `stopped: true` confirms disabled permission, inactive output, and released ownership. A lost reply leaves the result unknown.

A `message-schedule` read returns the last applied CW schedule in `saved`. The `profiles` and `drafts` objects each contain exactly `qrss`, `fskcw`, and `dfcw`. Entries are null or disabled schedules. A PUT carrying `draft` validates the complete recurrence and message and writes only a non-runnable draft for that modulation. It cannot set permission. Disable the active CW profile before editing its draft. Until explicit pause acknowledges an uncertain CW outcome, draft and disabled schedule writes are refused. A PUT carrying `schedule` applies the disabled settings and clears that modulation’s draft, or explicitly enables an unchanged applied selection. Use the current device, boot, and ETag for each write. A conflict requires a fresh read. The compact operations status omits profiles and drafts.

The same response contains `selection` with `mode`, `enabled`, and `wspr_applied`. To select an applied profile, send a revision-bound PUT with `select` containing the destination `mode` and a Boolean `stop` matching the observed permission. Confirm an enabled switch before sending it. The device stops the old schedule, verifies inactive and unowned output, and commits the destination disabled. A lost reply requires fresh status and selection readback before another mutation. Changing editors alone sends no selection.

The recurring CW schedule uses UTC `start_minute`, `start_second`, and `repeat_minutes`. Apply settings disabled before enabling the unchanged profile. The repeat interval includes the complete message, all copies and gaps, and preparation time. Changing a draft does not permit transmission.

Ordinary settings updates contain only intended fields. Omission preserves unrelated settings; explicit false and zero are values. Secrets are redacted on read and never reconstructed from redacted configuration. Reset is an explicit scoped operation. The complete resulting configuration is validated before its authoritative atomic transaction commits. Independent journal and profile transactions do not become one atomic write merely because a control view composes them.

Mutations require the current contract, exact device/boot target, and current If-Match revision, plus the selected carrier's authenticated authority. Profile generations and request identities retain their defined bindings. Malformed or unsupported context refuses before writes. No legacy full-save reconstruction, mutation retry, alternate peer, or carrier fallback is used.

A lost or malformed reply leaves the outcome unconfirmed. Read authoritative saved state and review the retained draft before another deliberate save. Restart and network effects retain complete-response delivery confirmation; USB requires the matching ACK. Disconnect cancels undelivered deferred effects, not durable writes or accepted jobs.

## Transports and access

Engineering HTTPS, authenticated consumer control, and local USB dispatch the same logical control documents to the same application authorities. Carrier selection never grants transmitter ownership. USB physical authority cannot be requested by a network caller. Consumer raw HTTP does not expose management mutations; authenticated encrypted wrappers remain mandatory. Public setup mutations remain scoped to their existing commissioning authority.

Public discovery grants GET access only to the explicit redacted public registry. Resource existence or write support does not make a resource public. Passwords, keys, and certificate material remain excluded. Public reads do not create or renew a login, claim a job, or authorize writes.

Session durations and payload budgets are typed policy data within documented implementation and security ceilings. Clients validate bounds and relationships rather than matching historical descriptor literals. Authentication semantics, units, enum meanings, and safety constraints remain fixed by the contract.

## Hardware and execution

Pin roles are exclusive. Drive and amplifier/filter changes retain boot activation and restart/output-inhibition latching, including A-to-B-to-A saves. An amplifier-enable pin is disabled by default. Lead and tail default to 200 ms and accept 0–1000 whole milliseconds. They surround one complete finite job; stop/fault cleanup disables the amplifier without waiting for normal tail. Readback does not measure amplifier readiness, RF power, or filter response.

Native schedules and admitted finite Test Tone operations use the same JobService. Job ownership, clock admission, and local RP2350 timing remain in the native executor. A settings save alone does not establish transmit readiness.

## Version policy and evidence

Only control major 1 is supported. The current policy fixes `Wsprry-Control/1`, `/api/control/v1/`, and schema ID `urn:wsprry:control:1`. The one current schema and its semantics evolve through coordinated Pi/Pico changes and both required integration suites. There are no historical views or per-resource generations. Optional features use defined extension points, and policy values stay within defined bounds. The authoritative [control policy](protocol/control-policy.json) and `scripts/check_control_policy.py` enforce these rules during configuration, metadata generation, and CI. Pi vendors the exact policy and checker with provenance hashes and validates them during generation and non-hardware CI.

Transport/authentication formats, flash records, and deployment manifests retain versions for their independently parsed bytes. Their identifiers do not reset when a control representation changes. Stored records are never reinterpreted under a cosmetically reset version.

Coordinated changes update Pico production handlers and every Pi/browser consumer, generated asset, adapter, fixture, and documentation. Both production network and USB integration suites must pass for the explicit candidate source pair. Contract digests identify reviewed artifacts; runtime compatibility does not require matching product versions, Git commits, or entire build digests. Software tests establish no physical USB, installation, service, timing, or RF qualification.

## Si5351 member settings

The current Control/1 schema defines optional `si5351` settings in config/config-update and GET `/api/control/v1/si5351`. RF activation requires an atomic complete `pins` plus `si5351` allocation; partial allocation, role conflicts, and invalid policy are refused before persistence. The read-only resource separates saved/boot settings, latched restart, storage health, nullable register/control evidence, raw measurement bounds, and clock-reference status. The ordinary descriptor admits both reference frequencies and wiring types on the standard allocation. A measurement profile match reports historical settings independently of execution eligibility. The optional current `gps` config and GET `/api/control/v1/gps` expose separate serial/PPS, time, position, and calibration evidence. GPS and Si5351 automatic-correction selections require a complete validated allocation and qualified association; [GPS/PPS](development/gps-pps.md) defines the exact semantics. See the [engine and reference contract](development/si5351.md).

## Finite Test Tone

Authenticated engineering, consumer, and local USB clients can use the optional `test_tone` capability to Review one absolute carrier, Start one finite direct-GPIO or Si5351 tone, read an identified request/job, and Stop that exact tone. The [native Test Tone contract](protocol/Native-Execution.md#authenticated-finite-test-tone) defines current closed documents, duration bounds, native admission, job-specific pad or synthesizer register evidence, retention/reconnect behavior, and the existing drive save/restart workflow. Raw public reads grant no Test Tone authority. WsprryPi gateway integration and an HP 437B Automation adapter are separate work.
