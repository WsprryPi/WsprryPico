# USB installer

The shared installer is `scripts/usb_installer.py` (version 0.3.0). It runs with Python 3.10 or newer and its standard library on macOS and Linux. Windows and WSL USB operation are unsupported. Integrity checks bind downloads to their source and CI provenance; physical behavior remains scoped to identified boards.

## Operator instructions

The canonical [installation/update guide](https://wsprrypico.readthedocs.io/en/devel/install.html) and [recovery/erase guide](https://wsprrypico.readthedocs.io/en/devel/maintain.html#recovery-and-reset) describe current operator actions. This document retains installer contracts, implementation boundaries, and physical acceptance scope.

## Full flash erase contract

The explicit erase operation removes all 4 MiB of external flash, verifies every byte against `0xff`, leaves BOOTSEL active, and creates no credential backup. Immutable ROM, chip identity, and OTP are outside external flash. Same-board serial/port/chip checks, durable intent, and retry behavior remain shared with the transaction implementation. A failed or interrupted check is unresolved. Existing host backups remain retained.

Interactive erase shares the install/upgrade terminal selection menu and requires `--board pico2_w --yes` before selection. Both running firmware and BOOTSEL boards can be selected. The selected serial, mode, and USB parent are rechecked under the device lock before preparing an erase transaction. Imported callers, unattended runs, and `--json-only` require an explicit serial; recovery retains its explicit serial and transaction requirements.

The deterministic erase checks include identity/port, explicit confirmation, uniform/blank flash, full-range comparison, a nonblank last byte, interruption, recovery, and preservation of existing backups. Reproduction commands remain in [the development guide](README.md).

### Physical erase applicability

The bounded CLI/core erase observation is Pico C / Pico 2 W / RP2350 on wspr4, USB `1545B6EFBF78028C`, device `c2a3a2a314c948b50a8562a1aeb69669`, USB parent `1-1.3`, USB-enabled picotool 2.3.0 and installer SHA-256 `f568a1abb1452c250ee3ffc9361005e1d9d72c8c2fd8b5a65e25f02b5a9a15f0`. The original image is `0.1.0-ci.39155533863.1`, source `0a7c05d1c41b`, with no configured standalone schedule. This observation covers an independently verified 4,194,304-byte blank readback after a full `0x5a` fixture, rejection of a nonblank final byte at `0x103fffff`, and successful repeat erase recovery. The all-`0xff` SHA-256 is `cd3517473707d59c3d915b52a3e16213cadce80d9ffb2b4371958fb7acb51a08`. Restoration was verified across the original 4 MiB and saved semantics. Physical power-cut/disconnect cases, the live Pi web route, other boards, and RF behavior are outside that observation. Current installed firmware is not asserted.

### Unattended guarded erase

`erase --software-bootsel --device SERIAL --board pico2_w --yes --json-only` requests the same guarded maintenance transition used by upgrade. It first verifies an idle, unowned device with inactive output and a disabled or absent standalone schedule. The exact boot target and configuration revision are persisted before reset intent. The firmware's existing maintenance response/ACK ordering applies; a lost ACK is settled only by observing the same USB serial and physical parent in ROM BOOTSEL. The RP2350 chip identity is verified again before erase. No wire command, forced reset, job stop, or 1200-baud takeover is added.

A failed transition retains its transaction without erasing flash. Inspect actual device state and use the printed same-board recovery transaction; do not repeatedly request reset. A legacy or unresponsive image can require physical BOOTSEL recovery. Omitting `--software-bootsel` retains manual preparation. The flag applies only to erase. Both routes erase all 4 MiB, independently compare blank flash, leave ROM BOOTSEL active, and retain existing host backups. Provisioning reset, software maintenance, and full flash erase retain different effects.

A lifecycle controller must acquire verified installation/recovery inputs and retain any required settings evidence before selecting erase. Erase itself never copies credential-bearing flash and does not promise to restore erased settings. Controller records belong outside the product or installer trees that an uninstall might remove.

## Image selection and planning

An explicit `--version` selects an exact semantic tag independently of the checkout or bootstrap branch. Without an explicit version or another image selector, the firmware branch defaults to **devel**. Branch resolution requires the `ci-devel` bookmark and its exact verified bundle. Explicit historical `main` selections and installed bundles retain their independent provenance checks. The bookmark is a locator; the selected manifest and immutable image hashes establish identity. Missing bookmarks, assets, or provenance cause refusal without substituting another branch, older image, or local compilation.

Output directories must be new. `--bundle DIRECTORY` revalidates a previously saved public bundle without another download. It cannot accompany another image selector. `recent_ci` reports additional run status separately from the immutable selected image. Missing or invalid downloads still cause refusal.

The ordinary path uses anonymous HTTPS and needs no Git, compiler, SDK, or GitHub account. A saved successful verification receipt remains usable after Actions retention expiry when the public bundle and exact hashes remain intact. HTTPS/repository ownership is the distribution trust boundary; checksums are integrity checks, not signatures.

The standard-library manifest policy is shared with CI. Verified release bundles use the current manifest schema and its bounded interpreter. Firmware version numbers grant no storage compatibility. Every selected image remains subject to flash-boundary, same-board backup, saved-settings, upgrade, and recovery guards. Pending transactions retain their original installer version and immutable bootstrap revision; resume them with that installer.

GitHub API rate limits are reported separately from a missing branch bookmark, permission failures, and connection errors. Refusals include the HTTP status and an earliest retry time in UTC, using GitHub's `X-RateLimit-Reset` and `Retry-After` headers. If both apply, the later time is used. Missing or invalid retry guidance requires at least a one-minute wait, identified as a minimum rather than a confirmed quota reset. The result includes `error_code: github_rate_limited` and `retry_at` in Unix seconds. The installer does not retry requests automatically or load GitHub credentials. A rate limit on optional additional-run status leaves the verified selected image usable and reports its reason separately in `recent_ci`.

## Installer source distribution

The standalone bootstrap fetches the Python installer and firmware-manifest schema from one immutable source revision. WsprryPi selects the configured main/devel branch head only after its canonical `software-build.yml` run and verification job have succeeded. It downloads both files through GitHub's Contents API at that SHA, checks Git blob identities, and stores their exact sizes, SHA-256 hashes, source, and verification receipt in private storage. A pending or unavailable check retains an already verified installer; a fresh client waits for successful verification. Installer source identity is independent of firmware tags.

Installer contract 1 retains `wsprrypico-usb-result/1`, `wsprrypico-usb-transaction/1`, firmware-manifest schema 1, and Python 3.10+. Installer implementation versions are independent of firmware image versions. Firmware is downloaded as a compiled UF2 from a separately verified firmware bundle; the operator's machine does not compile it.

Checked image plans and transactions retain their exact installer and schema. Recovery uses those local bytes offline, including existing contract-1 receipts, and never substitutes the current branch implementation. Pi cache budgets span installer versions and preserve unresolved recovery transactions.

Hardware-free checks:

```sh
python3 -B tests/usb_installer_tests.py
python3 -B tests/usb_tool_download_tests.py
```

Physical interruption/power-cut recovery, arbitrary downgrades, every board/host combination, and RF quality remain unqualified. Windows and WSL USB operation are unsupported. Software checks do not establish physical recovery success.

## USB dependency and device selection

Programming accepts **picotool 2.3 or newer within the 2.x series**, including the public [picotool 2.3.1](https://github.com/raspberrypi/picotool/releases/tag/2.3.1). The installer checks the version, USB support, and the command options needed for identity, backup, programming, verification, and erase. Older versions, prereleases, 3.x versions and builds without the required capabilities are refused. USB is a normal picotool capability; builds without libusb cannot access a connected Pico. The exact executable version and SHA-256 are recorded for each transaction. It accepts an explicit `--picotool /absolute/path/to/picotool`. The standalone entry can offer an official, size/SHA-256-verified picotool 2.3.1 download when no compatible executable is available. Its private cache, consent, extraction, recovery retention, and cleanup contracts are described in [managed tool downloads](#managed-tool-downloads). The imported Fleet entry never downloads or removes tools. Neither entry installs system packages or acquires an SDK, and the bootstrap must run as an ordinary user.

Discovery binds USB serial and physical parent. Application CDC roles are Console interface 0, Reserved interfaces 2/3, Management interface 4, and Logging interface 6; RFBench alone retains its diagnostic Commands exception. The installer uses the dedicated Console and Management roles; macOS places serial clients under their paired data interfaces. Tty suffixes are not roles. BOOTSEL identifies RP2350, so `--board pico2_w` explicitly confirms the board's wireless hardware. Re-enumeration must retain the serial and physical port.

Interactive device selection and initial BOOTSEL use are documented in the [operator guide](https://wsprrypico.readthedocs.io/en/devel/install.html). The installer rechecks selected serial, mode, and port before creating a transaction and under the device lock. Only the selected Pico is programmed.

Install/upgrade mode admission precedes programming. A BOOTSEL upgrade accepts an explicitly identified installed bundle or retained same-board flash-verified upgrade as its baseline. With neither input it returns a device-mode refusal. Direct upgrades support matching current History storage layouts and write a separate private transaction. The [operator procedure](https://wsprrypico.readthedocs.io/en/devel/install.html#direct-bootsel-upgrades) describes the checks and the settings evidence available with each baseline.

The standalone entry renders progress and results for a terminal when both output streams are terminals. Imported calls, redirected standard output, and `--json-only` retain the single `wsprrypico-usb-result/1` JSON response. `--json-only` disables device-selection, tool-download, and cleanup questions and BOOTSEL guidance. Progress describes actual transaction stages; completion requires the existing flash and application checks. Preflight refusals do not create recovery work; cleanup independently checks all retained transaction records before removing a managed tool.

Picotool command failures include the invoked command, exit status, and available stderr and stdout in the existing terminal or JSON error. Each output stream is limited to 4096 bytes, with a truncation marker when needed; invalid UTF-8 and terminal control characters are replaced. Transaction failures retain this diagnostic in their private failure record. Successful tool output remains internal to verification. A failed version check retains the underlying diagnostic alongside executable/runtime guidance.

## Linux picotool privilege boundary

Standalone Linux terminal serial-access repair is independent of picotool elevation. A denied management-port open reports the exact device and manual serial-access guidance. For an ordinary-user terminal, automatic repair checks that the path is a character device owned by `dialout`, or the exact root-owned `/run/lock/wsprrypico` directory with `dialout` ownership and mode 3770, resolves the invoking account by UID, and uses `sudo -v` followed by `sudo -n -- usermod -aG dialout -- USER` only if the account lacks membership. Existing membership skips sudo. After sessions, device locks, and the managed-tool lock unwind, `sg dialout -c` launches the same Python interpreter and installer file with shell-quoted arguments. The parent waits, retaining a curled bootstrap's temporary installer and schema until the child exits. A retained recovery transaction selects `recover` with its exact transaction, serial, state directory, picotool, and cleanup choice. Preflight failures reuse cached candidate bytes; if compilation or resolution finished before transaction creation, a private temporary bundle remains until the child exits. Neither path rebuilds or selects another published image. Otherwise the original arguments retain the selected serial. The child checks the original serial and physical USB port before continuing. An inherited retry marker prevents repeated automatic repairs. Python never runs as root. Imported, redirected, unattended, and JSON-only flows retain the diagnostic without changing account membership. Failure preserves recovery guidance.

The standalone Linux terminal flow first runs a read-only BOOTSEL `info -a` probe as the invoking user. A recognized USB-access failure can offer consent to use sudo for picotool only. `--sudo-picotool` supplies that consent in advance, but still requires an ordinary-user Linux terminal. Imported calls, unattended calls, JSON-only calls, macOS, and root invocations cannot select this option. Successful ordinary-user access does not invoke sudo.

Sudo authenticates directly through its controlling terminal with `sudo -v`; Python neither reads nor captures the password. The selected serial, physical USB parent, RP2350 type, and chip identity are checked again through a privileged read-only probe before privileged programming can proceed. Subsequent USB commands use the exact selected picotool path through `sudo -n --`; no shell or root Python process is used. Tool version checks, help, image-file inspection, downloads, transaction writes, and application management remain unprivileged. A failed write is never retried with elevated permissions. Expired sudo authorization fails the command and retains the ordinary transaction recovery behavior.

Before privileged flash reads, the installer creates a private, user-owned regular file with mode 0600. Picotool's save operation opens that file with `fopen("wb")`; it does not replace the inode. The installer verifies the inode, ownership, mode, full size, and independent flash comparison before consuming the backup. Recovery commands retain `--sudo-picotool` after successful privileged access. Sudo changes neither compatibility admission nor the same-board backup, flash comparison, journal preservation, or postboot verification requirements. No sudoers rules or udev settings are installed automatically. This is deterministic software coverage; physical sudo installation remains unqualified.

## Managed tool downloads

Missing or older Python is reported before bootstrap downloads begin. Windows, Git Bash, and WSL are rejected before USB access. An explicit `--picotool` selection never falls back to a download if it fails.

If no compatible executable is available on `PATH`, the installer checks its private cache and verifies a retained package before reuse. Reusing an existing executable or cached package needs no download consent. If neither is available, an interactive terminal offers an official download; an unattended command must explicitly allow it with `--download-picotool`. Flash confirmation through `--yes` does not authorize downloading tools. Requirements and available backup space are checked before firmware image resolution and device maintenance.

```sh
python3 scripts/usb_installer.py upgrade --branch devel \
  --board pico2_w --yes --download-picotool --tool-cleanup remove
```

The same arguments work with the piped `install_usb.sh` bootstrap. Interactive install, upgrade, and erase commands use a numbered Pico selector by default, including when only one board is connected. Optional `--device SERIAL` bypasses the menu for an explicit board; unattended and `--json-only` programming require it. Tool download and cleanup prompts read the controlling terminal, leaving piped script input and JSON stdout separate.

### Official packages and verification

The automatic download uses the reviewed picotool 2.3.1 packages from [Raspberry Pi v2.3.1-0 packages](https://github.com/raspberrypi/pico-sdk-tools/releases/tag/v2.3.1-0):

- macOS: the universal Intel/Apple Silicon ZIP.
- Linux ARM64: the AArch64 tarball, including 64-bit Raspberry Pi OS.
- Linux x86-64: the x86-64 tarball.

Other architectures require an existing compatible picotool or a supported host. An executable that cannot run reports architecture/runtime-library guidance. No SDK, compiler, or package manager is installed. System tools and `PATH` remain unchanged.

Archive size and SHA-256 are checked before extraction or execution. Extraction rejects links, special files, path traversal, duplicate paths, and oversized contents. The package's support files remain alongside the executable. A private copy of the verified archive allows later uses to check cached files against the official bytes, including detection of altered local receipts.

### Tool cleanup and recovery

Verified packages are reused under `~/.cache/wsprrypico-usb/tools`, without a new copy for each update. A lock protects managed tools throughout an update or recovery. Firmware transactions and backups remain under their existing private state directory and retention policy.

`--tool-cleanup ask` is the default. After the operation, a terminal offers to remove picotool, its retained archive, and support files only when the current run downloaded them. Previously retained packages are kept without a cleanup question. Without a terminal, the tool is kept. `--tool-cleanup keep` retains it without asking; `--tool-cleanup remove` explicitly requests removal of a managed package, including a retained one, without prompting. `--json-only` never asks questions; its default cleanup policy keeps the tool.

Cleanup removes only an unchanged installer-managed package. It never removes an existing user-installed picotool, firmware backups, or recovery records. Unfinished operations, unreadable/unknown recovery records, changed package files, or added user files prevent removal. An unresolved transaction retains its tool so the printed same-board continuation command remains usable. Small private lock/state-index files remain for safe reuse and recovery checks.

Temporary bootstrap files and incomplete download staging are removed on normal exit and handled interruptions. Cleanup failures are reported separately and do not replace a verified firmware result. No cleanup operation erases or changes the Pico's saved settings.

WsprryPi's imported installer entry does not download or remove tools. Fleet continues to use its configured host executable and shared verification logic.

## Preserving upgrade and recovery


An ordinary upgrade starts in the running application and takes its own fresh USB snapshot. It refuses active, owned, uncertain, faulted, or configured STOP state. It never sends STOP, claims RF ownership, or changes saved settings to obtain admission. Firmware must provide guarded USB maintenance, and the target manifest must declare `usb_maintenance: 1` and `postboot_verification: 1`. For verified older CI firmware without this operation, upgrade prepares a settings-preserving BOOTSEL migration and returns `awaiting_bootsel` with a private transaction path. It writes no firmware and sends no reset or STOP. The saved standalone schedule must already be disabled or unconfigured; the installer does not change that setting. An unconfigured board's automatic suspension remains intact.

When prompted, unplug the selected Pico, hold BOOTSEL while reconnecting it to the same physical USB port, then release BOOTSEL. Run `recover` with the returned transaction path (or choose **Continue after BOOTSEL** in WsprryPi). The standalone flasher prints a ready-to-run continuation command on stderr. Copy that command after reconnecting; it supplies the actual transaction, selected USB serial, board confirmation, `--yes`, picotool, and private state directory. Paths are shell-quoted, including paths containing spaces or quotes. The command uses the retained image without repeating image selection. A failed pending continuation repeats the reconnect guidance and command; preparation and failed continuation are not completed installation.

After the application reappears, the installer retries read-only verification within the existing 40-second startup window while the host assigns serial-port permissions. Each attempt rediscovers the selected serial and physical port. A persistent permission denial retains its serial-access repair guidance.

If programming fails after backup and compatibility checks, the flasher identifies the incomplete installation and prints a BOOTSEL recovery command. Leave a Pico already in BOOTSEL connected. A failure during postboot verification instead asks to keep the Pico connected and prints a verification retry command so an existing maintenance hold can be verified on the same boot.

For a piped `install_usb.sh` invocation, the continuation downloads the same immutable installer revision and works after the initial temporary directory has been removed. Its `WSPRRY_PICO_USB_INSTALLER_REVISION` value pins installer source only; firmware selection and the cached transaction remain separate. The bootstrap validates this value as a full lowercase commit SHA. Run the printed command as the same ordinary user, with the same USB permissions.

Continuation revalidates the checked target, installed CI receipt, preflight, USB serial, physical port, and RP2350 chip ID. It completes a verified full-flash backup and checks the old application bytes against the identified CI image before authorizing programming. It applies the same reserved-storage and postboot semantic checks as a guarded upgrade. A wrong board, changed image, incompatible reserved storage, or failed backup refuses without programming. Ordinary updates use no 1200-baud reset, forced takeover, mass erase, or settings transplant.

The pending transaction survives host and browser restarts. Keep the Pico idle and do not edit its settings during the reconnect. Starting `recover` before BOOTSEL is ready leaves the pending transaction available for another explicit attempt. The Pi keeps this member paused until verification and reconnection complete; it never treats the preparation result as a completed installation.

The acknowledged preflash hold excludes native execution admission, standalone slot/watermark reservation, application writes, and provisioning commits. A verified full-flash same-board backup precedes programming. UF2 validation checks exact normal RP2350 blocks, numbering, flags, contiguous ranges, sector-rounded erase extent, and the pinned E10 workaround. Picotool skips the validated workaround block; all bytes from offset `0x3ee000` through `0x400000` must read back unchanged before boot. This preserves the superset of saved progress, diagnostics, access/bonds, profiles, standalone configuration/watermarks, NTP learning, and boot reservation. It does not add an OTA partition.

The verified image launches using picotool's FLASH_UPDATE boot. Supporting firmware holds standalone scheduling and mutating admission until fresh USB identity/version/source and public saved semantics have been verified and a matching finish request is acknowledged. The host records release intent before sending it. A lost acknowledgement is ambiguous; same-boot recovery can inspect the actual hold rather than blindly replaying a reset or programming operation. A later normal power-on can follow the device's existing saved enablement; there is no persistent A/B rollback or guarantee of a hold across power loss. Installation does not qualify RF or enable a disabled schedule.

Host transactions and full-flash backups contain credentials and bonds. They stay outside Git and served roots, under owner-only `~/.local/state/wsprrypico-usb` or `/var/lib/wsprrypi/pico-usb`. Symlink ancestors are refused. Before a new transaction, prior successful history is pruned to two records and unchanged/refused history to eight, dropping either after seven days. Pruning runs only on invocation, and the new transaction can add one record. Eight unresolved records block new work rather than deleting recovery evidence. Device locks serialize installers and the optional Pi runtime. Recovery revalidates the exact cached image, backup, serial, and physical parent. It does not transplant banks, blindly restore flash, erase saved state, or promise arbitrary downgrades. If backup never completed, a record is not authority to program: inspect the unchanged image and perform deliberate BOOTSEL recovery.

Results are JSON `wsprrypico-usb-result/1`. Exit 0 means the requested operation completed or prepared an `awaiting_bootsel` continuation. Only `complete` establishes finished installation. Exit 2 is refusal/failure before ambiguous programming, and 3 means a retained transaction needs recovery. Cancellation within a transaction retains its last durable stage. Failed transactions also retain `failure_reason` in the private record. A successful tool process or USB appearance is insufficient for upgrade success.

## Preserving-upgrade applicability

Physical same-image preservation covers a Pico 2 W / RP2350 on Linux AArch64 host `wspr5a`, USB serial `1545B6EFBF78028C`, physical parent `3-2`, and device `c2a3a2a314c948b50a8562a1aeb69669`. The installer is 0.2.0 at `1b8d51b22365b6d183029862cad56918067a1590`; firmware is `0.1.0-ci.39953536554.1`, source `3ffd65ec5c0c9856739dd5707f1df9716aace5ee`, normal `pio-dma-gp2` engine at 138 MHz. USB-enabled picotool 2.3.1 supplies programming. No RF job forms part of this scope.

The tested states include an unconfigured board and a populated configuration with a nondefault hostname, station, manual PPM, selected frequency, saved draft, and disabled schedule. Both retain identical programming readbacks across 4 MiB and matching postboot saved semantics. The tested contract-1 reserved range starts at `0x3ee000`; this is not the current contract-2 `0x3ec000` application boundary. The unconfigured state is restored from a same-board backup with full readback verification. These results apply to the identified same-image transactions; they do not establish every cross-version migration, host/platform, or RF qualification. Current preserving-upgrade, transaction-retention, and installed-bundle reconciliation requirements remain authoritative.

## Explicit developer builds

Existing pinned SDK 2.3.1 (`079c6f39023649b154152db30f1d781e884879bc`), submodules, Arm GNU 15.3.1 and picotool sources are prerequisites. Compilation invokes the accepted normal `scripts/build_pico.sh` target with a new build directory and its linked engine, flash, USB, stack, and heap checks. It validates generic network-disabled, credential-free defaults, and the linked USB update contract.

For an offline end-to-end check, set the same SDK and picotool source environment variables and run `python3 -B tests/usb_installer_normal_bundle_test.py /new/private/test-directory` from the repository root. The test accepts a dirty checkout, builds the normal RF-capable image, verifies the linked identity and application boundary, and reopens the generated version 4 bundle with `plan`. It leaves the build and bundle in the new directory and requires no USB device.

The explicit developer commands use the selected source revision and a new build directory; these are separate from ordinary public-image installation:

```sh
PICO_SDK_PATH=/existing/pico-sdk \
PICOTOOL_FETCH_FROM_GIT_PATH=/existing/populated-dependencies \
python3 scripts/usb_installer.py plan --branch devel \
  --local-build /path/to/WsprryPico --source-revision FULL_SOURCE_SHA \
  --build-dir /new/private/build --allow-dirty --output /new/local-bundle
python3 scripts/usb_installer.py upgrade --branch devel --local-bundle /new/local-bundle \
  --board pico2_w --yes --picotool /path/to/picotool
```


`--local-variant si5351-engineering` explicitly selects the `WsprryPico-Si5351Engineering` target. Its retained bundle is labelled `si5351-engineering`, never normal or publicly qualified firmware. Ordinary developer builds keep the engineering output gate off. This variant uses the same preservation, same-board reference, and postboot transaction.

`--allow-dirty` explicitly selects a development build; omit it for a clean checkout. Source HEAD, actual dirty identity, and input digest are retained, and source inputs must remain unchanged during compilation. Local metadata is private developer evidence, never a public CI receipt. These bytes enter the same image, backup, preservation, and postboot transaction. A previous local image needs its same-board compact image reference and an exact flash match; a version string alone cannot identify it. Source ancestry/downgrade checks still apply, so an unavailable or divergent source comparison refuses. Generic local-image references are retained separately from expiring secret backups, with a maximum of 32 boards; retire an unused reference explicitly before adding another board.

### Deployment handoff and reference reconciliation

Deploy developer firmware through the shared installer using the generated `--local-bundle`, including for integration and hardware validation. Keep that exact two-file bundle with the deployment evidence so a later operator or another installer host can identify the installed image. The installer records the same-board reference after verified deployment. Direct `picotool load` scripts bypass that handoff and must not be used as a substitute for the installer transaction.

To upgrade an existing local deployment whose compact reference is absent or stale, supply its original bundle independently of the new firmware selector:

```sh
python3 scripts/usb_installer.py upgrade --branch devel \
  --installed-bundle /path/to/original-local-bundle \
  --board pico2_w --yes --picotool /path/to/picotool
```

`--installed-bundle` is an explicit baseline import, not a target-image selector or a force option. It accepts the original verified public bundle or a local `0.0.0-devel` bundle independently of the candidate selector. Public baselines retain their original manifest, CI receipt, and image bytes even after an editable semantic tag changes. The running firmware version and embedded source must match the original bundle before reset; the actual application flash must then match before programming. Equal semantic versions never substitute for byte identity. A moved public tag without its original verified bundle refuses before reset. Public imports never rewrite a local development-image reference. The original bundle's source identity must match the running application, and source ancestry checks still apply. The importer copies the validated bundle into private transaction storage before guarded maintenance, then requires the selected board's full flash backup to match the supplied application image exactly. Only after that comparison does it repair the compact reference; no firmware programming is authorized by a version string, receipt, or reference edit alone. The normal reserved-flash and saved-semantics checks cover the subsequent upgrade. An incomplete or mismatched bundle refuses without replacing the reference; a flash mismatch after guarded reset retains the backup and recovery transaction without programming firmware.

If only an old build tree remains, regenerate its bundle through the pinned `plan --local-build` procedure above and require the resulting UF2 to match the retained deployed UF2 byte for byte before using it. Do not invent build-input metadata or relabel another image. Without a matching bundle and image, retain the device and its evidence for deliberate recovery.

## Transaction retention

Completed install/upgrade histories are limited to two transactions, and pre-programming refusals to eight, with a seven-day lifetime. Cleanup runs before new work and after a verified completion or unchanged refusal. The current transaction is retained even if an older record has a future timestamp. Unresolved records and their backups are never evicted; eight unresolved transactions block new work while explicit recovery remains available. An explicit full erase retains other host backups and histories.

A cleanup failure adds `retention_warning` to the result. It does not replace a verified firmware result, discard an unresolved transaction, or expose private paths. Retained records from an older installer use their original printed continuation command, which downloads that exact installer revision.

## Bootstrap and Pi access

The bootstrap resolves its installer source revision once and retrieves the core and schema at that immutable revision. Firmware branch selection remains independent. Current invocation instructions live in the [operator installation guide](https://wsprrypico.readthedocs.io/en/devel/install.html).

WsprryPi's selected USB Pico controls call the identified deployed core. The adapter verifies an independently published compatible installer and its hashes; browser requests cannot supply commands, URLs, or local paths. Only the selected member is held, with a private persistent marker across service restart. The marker remains until core verification and Pi USB reconnection both succeed. Network-only selections do not offer a USB update. Local compilation remains an explicit host command.

### Saved and transient suspension

Postboot verification compares saved suspension strictly when a standalone configuration exists. With no saved configuration, automatic unconfigured suspension and the temporary verification hold are runtime observations; their different startup values do not represent a saved-settings migration. Configuration absence, saved progress, hostname, frequency, calibration, watermark, and message schedule remain independently compared. Job ownership and inactive output remain admission requirements for every maintenance operation.

### Shared runtime locks on Linux

The standalone installer opens existing serial locks without `O_CREAT`, which Linux `fs.protected_regular` can refuse for a different owner in the shared sticky directory. A missing lock is created exclusively; a concurrent creator is followed by one no-follow reopen. The inode and foreign ownership are preserved, exclusive nonblocking locking is unchanged, and only the current owner's regular lock can have its mode adjusted. No lock deletion or system protection change is a recovery step. Pi runtime lease callers must follow the same open-existing rule for cross-user handoff.


## History storage transition

Storage contract 3 moves the exclusive application end to `0x103ea000`. The new 8 KiB reservation is independent of the existing UDP logging and other saved regions. The first upgrade from an independently verified legacy image requires `--initialize-history-storage`. The verified legacy image, existing preserved regions, and exact board must be admitted before the installer erases the new reservation. Preserve the reservation byte-for-byte on subsequent upgrades. The installer excludes it from retained flash readback artifacts and binds recovery to the observed region digest.

The supported installer refuses a downgrade that returns the region to application space. Retire the affected Pi authorities before any raw recovery that can restore earlier keys or counters. Recommission with fresh assignments and keys after rollback-capable recovery.

## Recover and Update

Use `recover-update` when an upgrade verified the flash write but the running Pico remains in verification hold and needs a different normal image. An interrupted transfer of the same image uses ordinary `recover`. The correction requires the original private upgrade receipt, preflight, image, redacted flash evidence, unchanged History, and a compatible checked replacement. Leave the board powered until the installer explicitly requests BOOTSEL. Confirm independent RF containment, disabled schedules, and no active job.

1. Check the replacement with `plan`. Supply `recover-update --device SERIAL --board pico2_w --yes --transaction ORIGINAL --bundle CHECKED_DIRECTORY` using the original state directory and selected branch. Use `--local-bundle` for a normal developer bundle. Source changes require an ancestry check. For offline source verification use the corresponding `--source-checkout`.
2. The first invocation checks the held application and records a private checkpoint. Only after `correction_awaiting_bootsel`, reconnect in BOOTSEL on the same port and use the displayed continuation. It checks the original image and two live flash reads. A first Signal migration must have exactly the initial disabled generation, the correct legacy marker and retained drafts, and matching hardware, credentials, filters and logging. Unexpected changes stop the operation.
3. A separate transaction backs up the current migrated state and binds the original evidence. A failed write requires that successor for recovery. Programming verifies the entire reserved suffix before a flash-update boot. The installer compares saved settings against the original expected migration exactly once and returns `application_verified_maintenance_held`. No transmission or verification release is authorized by this result.
4. Inspect the held state. Only when release is intended, use `recover --device SERIAL --board pico2_w --yes --transaction SUCCESSOR --finish-verification` with the same installer. A changed boot, revision, or saved value blocks release. A lost finish acknowledgement is reconciled against the same boot. Check for `complete` and disabled transmission before handback. Keep the linked receipts, installer versions, and backups private. The predecessor remains historical evidence and consumes a recovery slot. Do not edit, replace, or discard either receipt.

Run the hardware-free rehearsal with `python3 -B tests/recover_update_test.py DRIVER OLD_BUNDLE CORRECTED_BUNDLE`. It uses two distinct normal local v4 bundles from the same source revision and the host `usb_management_driver`. The test models an interrupted write and lost finish acknowledgement. Physical enumeration, power interruption, and flash timing require separate qualification.
