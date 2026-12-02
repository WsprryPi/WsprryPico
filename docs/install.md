# Install or update firmware

## Start here

Choose your computer and what you want to do. The recommended installer keeps backups and verifies the installed firmware. **Run it as your ordinary user, without putting `sudo` before the installer command.**

| If you are using… | And you want to… | Go here |
| --- | --- | --- |
| Linux or macOS | Install WsprryPico for the first time, including over another program | [Get the installer and identify the Pico](#get-the-installer-and-identify-the-pico), then [First installation](#first-installation) |
| Linux or macOS | Update an existing WsprryPico and preserve settings | [Get the installer](#get-the-installer-and-identify-the-pico), then [Preserve settings during an update](#preserve-settings-during-an-update) |
| Windows | Copy firmware directly over USB | [Windows manual UF2 installation](#windows-manual-uf2-installation), available but not recommended |
| Linux | Set up USB access without sudo for future installations | [Optional Linux USB permission setup](#linux-usb-permission-setup) |

If the installer cannot open the Pico, use [Linux BOOTSEL access checks](#check-linux-bootsel-access). If a Windows file copy fails, use [Windows UF2 copy checks](#check-a-windows-uf2-copy).

## Before you begin

Firmware is the program stored on the Pico. Use a USB **data** cable to install or update it. Enter the installer commands in a **Terminal application on your computer**. The Pico's text Console and your browser's address bar cannot run them.

The recommended USB installer uses native macOS or Linux, Python **3.10 or newer**, and `curl`. The installer reports missing or unsupported Python with instructions before downloading its code. The installer script does not support Windows, Git Bash, or WSL. Windows users can use the [manual UF2 path, available but not recommended](#windows-manual-uf2-installation). **Run the installer as your ordinary user, without `sudo`.** On Linux, the installer can use `sudo` for picotool USB access and to [repair serial group access](#check-running-firmware-serial-access), while Python continues as your ordinary user. Use a local login account with sudo rights. To avoid sudo during installation, complete the optional [USB permission setup](#linux-usb-permission-setup) and ensure your account has serial access.

The curl commands in this guide omit `--proto '=https' --proto-redir '=https'` for brevity when typing or copying them. **Adding these options is recommended for protection:** they restrict downloads and redirects to HTTPS. Insert them after `curl -fsSL`, especially when piping a downloaded script directly to Bash. The bootstrap script keeps these restrictions on its own downloads.

(select-recommended-firmware)=
## Select firmware

The current installer selects the latest verified development firmware with `--branch devel`. The [published development download](https://github.com/WsprryPi/WsprryPico/releases/tag/ci-devel) identifies the selected version and source revision. Review the [release notes and qualification scope](reference/releases.md).

Use a build with the current release manifest. If the published development download predates that manifest, the installer stops before programming. An exact version may be selected with `--version VERSION` when its bundle uses the current manifest.

## Get the installer and identify the Pico

Prepare the Pico **before running the installer**:

- **First WsprryPico installation, including a Pico running another program:** disconnect the Pico, hold its onboard **BOOTSEL** button while reconnecting the USB data cable, then release the button. Leave it connected in BOOTSEL for selection and installation. The installer recognizes BOOTSEL devices and the WsprryPico application USB identity; another running program may not appear.
- **Update existing WsprryPico firmware:** complete [update preparation](#preserve-settings-during-an-update) and leave the firmware running normally. Use `upgrade`, and enter BOOTSEL only if the installer requests it. If an interrupted update already has a retained transaction, follow its printed recovery command.

Open a terminal in a folder where you can keep the installer. Download the small launcher script as `install_usb.sh`, inspect it in a text editor, and run it as your ordinary user. Keep using this folder for subsequent commands that begin with `bash install_usb.sh`:

```sh
curl -fsSL \
  https://raw.githubusercontent.com/WsprryPi/WsprryPico/devel/scripts/install_usb.sh \
  --output install_usb.sh
```

Run the installation or update command below, then choose the intended Pico from the numbered menu. The menu shows each board's USB serial, mode, and USB port. Compare these details before choosing; even a single board requires a deliberate selection. Press Enter to cancel. You do not need to copy a serial number into the normal terminal commands.

If no Pico appears, check the preparation above and the USB data cable. A BOOTSEL device can appear in the menu even when Linux permissions prevent picotool from accessing it; allow the installer's picotool sudo prompt, or complete [Linux USB permission setup](#linux-usb-permission-setup).

### Optional explicit or unattended selection

Add `--device SERIAL` to an `install`, `upgrade`, or `erase` command to select a known board directly instead of using the menu. Replace `SERIAL` with that board's exact USB serial, which differs from the full stable device ID shown by firmware. Explicit selection is optional in a terminal and required for unattended or `--json-only` programming. See the [unattended example](#picotool-download-and-cleanup) for tool download and cleanup options.

To list recognized boards without starting an installation or update, use:

```sh
bash install_usb.sh discover
```

### Run directly with curl

You can also download and run the launcher without saving a copy yourself. For a first installation, hold **BOOTSEL** while connecting the Pico, release it, then run this from a Bash terminal as your ordinary user:

```sh
set -o pipefail
curl -fsSL \
  --connect-timeout 10 --max-time 60 --max-filesize 1048576 \
  https://raw.githubusercontent.com/WsprryPi/WsprryPico/devel/scripts/install_usb.sh \
  | bash -s -- install --board pico2_w --yes --branch devel
```

Choose the intended Pico from the numbered menu. The installer checks existing flash before programming the selected verified development image. It stops if it finds existing saved data.

For an existing WsprryPico, use `upgrade`. A running Pico supplies its settings through USB and the installer requests BOOTSEL when ready. If the running application cannot provide settings, the local installer can start a preserving upgrade directly in BOOTSEL using the exact installed bundle or a retained same-board transaction. See [direct BOOTSEL upgrades](#direct-bootsel-upgrades).

The selection menu and any picotool download or cleanup questions use the terminal rather than the piped script input. Optional `--device SERIAL` selection bypasses the menu; unattended use requires it and the explicit download/cleanup options below. Resolve reported network or DNS errors before retrying. If an installer transaction was created, follow its status and recovery guidance before starting another update.

Terminal runs show progress and a readable result. Add `--json-only` for JSON without questions or terminal guidance. Programming in this mode requires `--device SERIAL`. Redirecting standard output also retains the JSON result while terminal questions and guidance stay on standard error.

## First installation

1. Disconnect the selected Pico. Hold its onboard **BOOTSEL** button while reconnecting the data cable, then release it.
2. Run the installer. Confirm that the numbered selection is your **Pico 2 W**:

   ```sh
   bash install_usb.sh install --board pico2_w --yes --branch devel
   ```

3. Keep USB connected through programming and verification. A final verified result, followed by the running firmware identity, confirms completion.

After successful installation, leave the Pico powered and continue to [Connect to your Pico](connect.md). Its setup Wi-Fi lets you save the network details and open the control page.

The command selects verified development firmware. If an existing application cannot be identified, stop and inspect the refusal; do not assume that replacing it can preserve its settings.

### Erase and reinstall from a Raspberry Pi

Use the [USB full flash erase](maintain.md#recovery-and-reset) command when the installer can access the board. If a Raspberry Pi can mount the Pico's BOOTSEL drive but lacks a usable picotool, Raspberry Pi's `flash_nuke` UF2 can erase the firmware and saved settings. This makes no backup. It writes a `NUKE` marker, and copying it does not verify the erased flash by readback.

1. If a controller uses the selected Pico, [release the USB connection](wsprrypi.md#standalone-installer-on-a-wsprrypi-host) first. Disconnect any other RP2350 devices. Remove all power from the selected Pico, including a separate VSYS supply, then hold **BOOTSEL** while reconnecting its data cable to the Pi. Release BOOTSEL after connecting.
2. Run `lsblk -o NAME,TRAN,SIZE,LABEL,MOUNTPOINTS` on the Pi. Confirm that the selected Pico presents the `RP2350` drive. If it is missing, check the data cable and repeat BOOTSEL entry. Copy this entire block into Bash on the Pi, including the parentheses:

   ```bash
   (
   set -euo pipefail
   mapfile -t pico_devices < <(sudo blkid -t LABEL=RP2350 -o device)
   if (( ${#pico_devices[@]} != 1 )); then
       printf '%s\n' 'Expected exactly one RP2350 drive. Check the USB connections.' >&2
       exit 1
   fi

   erase_download=$(mktemp -d)
   trap 'rm -f "$erase_download/flash_nuke.uf2"; rmdir "$erase_download"' EXIT
   curl -fsSL --proto '=https' --proto-redir '=https' \
       https://datasheets.raspberrypi.com/soft/flash_nuke.uf2 \
       --output "$erase_download/flash_nuke.uf2"

   pico_device=${pico_devices[0]}
   pico_mount=$(findmnt -n -S "$pico_device" -o TARGET || true)
   if [[ -z "$pico_mount" ]]; then
       sudo mkdir -p /mnt/pico-erase
       sudo mount -o sync "$pico_device" /mnt/pico-erase
       pico_mount=/mnt/pico-erase
   fi
   sudo cp "$erase_download/flash_nuke.uf2" "$pico_mount/flash_nuke.uf2"
   sync
   )
   ```

3. Leave the Pico connected and wait for it to return to BOOTSEL. Stop if the block reports an error. Follow [Get the installer](#get-the-installer-and-identify-the-pico) to download the launcher. To install the current published `devel` image, run this as your ordinary user:

   ```sh
   bash install_usb.sh install --branch devel --board pico2_w --yes \
     --replace-unidentified-application
   ```

   Use `--replace-unidentified-application` here only after deliberately erasing the selected Pico with `flash_nuke`. It permits replacement of the marker, while the installer still checks the saved-state regions. Confirm the selected board's serial and port. The published image can lag the source branch.

4. Wait for the verified result and check the reported version and source. If the installer requests recovery, use its printed continuation command with the same Pico. After verification, continue with [first Wi-Fi setup](connect.md#first-wi-fi-connection). Review the new settings before re-enabling schedules or restoring a paused controller.

## Preserve settings during an update

1. Disable both saved schedules and confirm that the Pico is idle, inactive, and unowned. Use [Stop native schedules and readback](operate.md#status-stop-and-connection-loss) when needed. For an active [Test Tone](operate.md#conducted-test-tones-from-a-local-client), use the measurement client's Stop control and confirm the result. Resolve STOP or fault states before updating. If WsprryPi uses this USB connection, follow [the standalone-on-Pi procedure](wsprrypi.md#standalone-installer-on-a-wsprrypi-host).
2. Run:

   ```sh
   bash install_usb.sh upgrade --board pico2_w --yes --branch devel
   ```

3. Choose the intended Pico from the list. The installer uses its USB serial number and port to keep the update tied to that Pico. It checks compatibility, backs up flash memory, and verifies saved settings after programming.
4. If the installer displays **awaiting_bootsel**, reconnect that same Pico to the same USB port while holding BOOTSEL. Run the exact continuation command printed by the installer. WsprryPi offers **Continue after BOOTSEL**.
5. After a successful update, open the control page and unlock controls. Saved station details and pins load automatically; check them, then use **Read saved frequency** to check the WSPR frequency. Reload the page only when you want to replace browser edits with saved values. Check the firmware version and source revision in the installer's result; the [USB Console `INFO` reply](usb.md#read-the-address-and-web-service-status) can read them again. Review [transmit readiness](operate.md#before-transmitting) before enabling and applying a schedule again.

Preparation or a BOOTSEL prompt is not a completed update. If interrupted, keep the private transaction and backup directories and use the printed same-board recovery command. Do not start a new image selection in place of that transaction. Backups contain credentials; keep them private.

### Upgrade from RC3 to RC4

Disable both saved schedules, confirm the Pico is idle, and leave it connected by USB in normal operating mode. On the connected Mac or Linux host, run this command in Bash as your ordinary user to install RC4 and preserve saved settings.

```bash
set -o pipefail
curl -fsSL \
  --connect-timeout 10 --max-time 60 --max-filesize 1048576 \
  https://raw.githubusercontent.com/WsprryPi/WsprryPico/devel/scripts/install_usb.sh \
  | bash -s -- upgrade --board pico2_w --version 1.0.0-rc.4 \
      --initialize-history-storage --yes
```

Use `--initialize-history-storage` once, on the first upgrade from the legacy RC3 flash layout. It initializes the new 8 KiB History region. If the Pico already uses the current layout, including after a development firmware upgrade, omit `--initialize-history-storage` and keep `--yes`. The installer checks the installed layout and preserves existing History on subsequent upgrades.

### Upgrade to devel firmware

To upgrade to the latest published `devel` firmware, complete the [update preparation](#preserve-settings-during-an-update) and leave the idle Pico running normally over USB. Run this command from a Bash terminal as your ordinary user:

```sh
set -o pipefail
curl -fsSL \
  --connect-timeout 10 --max-time 60 --max-filesize 1048576 \
  https://raw.githubusercontent.com/WsprryPi/WsprryPico/devel/scripts/install_usb.sh \
  | bash -s -- upgrade --branch devel --board pico2_w --yes
```

Select the intended Pico when prompted. The installer checks compatibility, backs up flash, and verifies retained settings through the same update process described above. Start with the firmware running normally; if the installer requests BOOTSEL, follow its printed continuation command for the same board and USB port. After a successful update, review saved settings and transmit readiness before enabling a schedule.

### Update a Pico with development firmware

If the installer computer has no matching local-image reference for the firmware on the Pico, obtain the original developer bundle from whoever deployed that firmware. Add `--installed-bundle /path/to/original-bundle` to the upgrade command. This identifies the firmware already on the Pico; `--branch devel` still selects the new public firmware. The installer checks the bundle and source compatibility, then backs up this Pico. It compares the program stored on the Pico with the supplied image before repairing the local reference and installing the update. Saved settings receive the same preservation checks and checks after restart as an ordinary upgrade.

Do not delete the reference, edit its source identity, or erase the Pico to get past a refusal. If the original bundle is unavailable or does not match, stop and retain the reported transaction for support. A firmware version or source string alone is insufficient to preserve settings safely.

(windows-manual-uf2-installation-available-but-not-recommended)=
## Windows manual UF2 installation

Windows can copy a firmware UF2 file directly to a Pico 2 W in BOOTSEL mode, using the board's USB drive. This path is **available but not recommended**. It bypasses the recommended installer, and this procedure has not been tested on Windows hardware with this WsprryPico release. Raspberry Pi documents the underlying [BOOTSEL and UF2 loading process](https://www.raspberrypi.com/documentation/microcontrollers/c_sdk.html).

The recommended alternative is to connect the Pico to a native Linux computer, such as a Raspberry Pi, and run the installer there. You can control that computer from a Windows terminal using SSH, a remote terminal connection. The Pico must be plugged into the computer running the installer.

### Protections bypassed by manual copying

Manual copying skips these installer protections:

- A complete backup of the Pico's flash memory and a check that saved settings are compatible with the new firmware.
- Checks that installation and recovery apply to the same Pico, plus a saved record for continuing an interrupted update.
- Reading back flash memory to check programming and checking the running firmware and saved settings after restart.
- Checks of the release's source and build records and the data already stored on the Pico.

The checksum step below checks that the downloaded file matches the published checksum. It does not verify the release's source or provide a digital signature.

Copying a UF2 replaces the firmware program without erasing all flash memory or performing a factory reset. Existing settings or another program's data can remain. **Saved settings are not guaranteed to survive or remain compatible**, and an enabled saved schedule may resume when the new firmware starts. Use the recommended installer when you need to preserve a configured Pico's settings. Keep any existing installer bundles, backups, and recovery records. A manual copy does not update them to describe the newly installed firmware.

### Copy the recommended release from Windows

1. Confirm that the board is a **Pico 2 W**. On a configured Pico, disable both saved schedules and confirm inactive, unowned output before disconnecting it. Record settings you may need to enter again. If another program is installed, expect to replace it. This procedure makes no backup.
2. In your Windows browser, open the [recommended release, version @RECOMMENDED_FIRMWARE_VERSION@](https://github.com/WsprryPi/WsprryPico/releases/tag/v@RECOMMENDED_FIRMWARE_VERSION@). Expand **Assets** and download **`WsprryPico-@RECOMMENDED_FIRMWARE_VERSION@-pico2_w.uf2`** and **`SHA256SUMS`** into the same folder. Choose the named UF2 asset, rather than GitHub's **Source code** archives. Keep the original filenames. If either asset is missing, confirm the version at the top of the release page and expand the full asset list. Wait for both files to be available; source archives cannot replace them.
3. Open that folder in File Explorer, right-click an empty area, and choose **Open in Terminal** or **Open PowerShell window here**. Use a PowerShell tab and run:

   ```powershell
   Get-FileHash -Algorithm SHA256 -LiteralPath '.\WsprryPico-@RECOMMENDED_FIRMWARE_VERSION@-pico2_w.uf2'
   Get-Content -LiteralPath '.\SHA256SUMS'
   ```

   The **Hash** column from the first command is a SHA-256 checksum, a fingerprint of the downloaded file. Compare every character with the checksum beside that exact UF2 filename in `SHA256SUMS`. Uppercase and lowercase letters are equivalent. If they differ, or a command fails, stop; do not copy the firmware to the Pico.

4. Disconnect the Pico. Hold its onboard **BOOTSEL** button while reconnecting it to the Windows computer with a USB **data** cable, then release the button. File Explorer should show a drive named **RP2350**. Connect only the intended Pico during this procedure. If the drive does not appear, check the cable and repeat the BOOTSEL connection. This copy method requires no installer script, picotool, or administrator session.
5. Copy the downloaded **`.uf2` file** onto the **RP2350** drive. Keep the USB cable connected during the transfer. The drive normally disappears when the Pico restarts. This disappearance alone does not confirm that the intended firmware is running correctly. If Windows reports an error or the board stays in BOOTSEL, use [Check a Windows UF2 copy](#check-a-windows-uf2-copy) below.
6. After startup, continue to [Connect to your Pico](connect.md). Existing Wi-Fi settings may still apply. Use **About this Pico / Diagnostics**, or the [USB Console `INFO` command](usb.md#open-the-console-in-a-browser) in desktop Chrome on Windows, to check the firmware version and source against the selected release. Review saved settings, pins, and [transmit readiness](operate.md#before-transmitting) before enabling a schedule. If you cannot confirm the firmware version and source, installation remains unverified.

Keep the downloaded UF2 and checksum file for reference. They do not contain a backup of your Pico or a record for continuing an interrupted installation.

### Check a Windows UF2 copy

If Windows reports a copy error, first check whether the Pico has restarted and the selected firmware is running, using step 6 above. The BOOTSEL drive disappears during a normal restart; a Windows message alone does not confirm whether programming succeeded.

If the intended firmware is not running:

1. Reconnect while holding **BOOTSEL**. Check that **RP2350** appears in File Explorer. If it does not, try a known USB data cable and a direct USB port without a hub.
2. Check the downloaded filename against step 2. It must be the Pico 2 W UF2 for the selected release. Repeat the checksum comparison. If it differs, download both files again from that same release and compare them before copying.
3. Copy the verified UF2 to **RP2350** again and keep the cable connected. After restart, repeat the firmware-version and source check. Do not copy a source archive, a file for another Pico model, or an erase image to work around a failure.
4. If the drive remains in BOOTSEL or the firmware still cannot be verified, use the recommended installer on macOS or native Linux. Its device-information checks and actual picotool error can identify a USB-access or programming problem that File Explorer does not explain. Keep the exact Windows error and the results of the cable, port, file, and checksum checks for comparison.

## Linux USB permission setup

This is optional if you allow the installer to use sudo for picotool. Use it when you want USB programming to work without sudo on future runs.

Complete these steps once on the Linux computer connected to the Pico. Use the same login account you will use to run the installer. These steps also apply when that computer is a Raspberry Pi. macOS users can skip to [Select recommended firmware](#select-recommended-firmware).

Linux needs a USB access rule and permission for your account to use it. Installing picotool or its dependencies alone does not grant this access. The standalone installer does not install this rule or add your account to `plugdev` automatically. The steps below install Raspberry Pi's [picotool USB rule](https://github.com/raspberrypi/picotool/blob/2.3.1/udev/60-picotool.rules) and add your account to its `plugdev` access group. You do not need an SDK or compiler, and you do not need to build picotool.

1. Open a terminal as your usual account. Run:

   ```sh
   whoami
   ```

   The result should be your login name, such as `pi` or `wsprdaemon`, rather than `root`. If it says `root`, leave that administrator session and sign in as your usual account before continuing.

2. In a folder where you can save a file, download the rule:

   ```sh
   curl -fsSL \
     https://raw.githubusercontent.com/raspberrypi/picotool/2.3.1/udev/60-picotool.rules \
     --output 60-picotool.rules
   ```

   Wait for the download to finish successfully. If it reports an error, stop and resolve that error before continuing.

3. Run each line below in the same terminal. Copy the commands exactly; `$(id -un)` supplies your current login name automatically. `sudo` may ask for your login password; the terminal does not display characters while you type it. If your account cannot use `sudo`, sign in with a local user account that has sudo rights. Run this setup and the installer from that account.

   ```sh
   sudo install -m 0644 60-picotool.rules /etc/udev/rules.d/60-picotool.rules
   sudo groupadd -f plugdev
   sudo usermod -aG plugdev "$(id -un)"
   sudo udevadm control --reload-rules
   ```

   Stop if any command reports an error. These are the system setup commands that need `sudo`; the firmware installer runs as your ordinary user.

4. Log out of your Linux account and log back in so the new group membership takes effect. If connected through SSH, disconnect and reconnect. Opening another terminal without logging out does not activate the new group membership. Run:

   ```sh
   id -nG
   ```

   Check that the list includes `plugdev`. If it does not, run `whoami` to confirm that you are using the account from step 3. Repeat the `usermod` command from that account, then log out completely and log back in before checking the group list again.

5. Disconnect and reconnect the Pico so the reloaded rule applies. Use BOOTSEL for a [first installation](#first-installation); leave existing WsprryPico firmware running normally for an upgrade.

Return to the installer commands above **without `sudo`**. Running the installer as root uses a different private cache and recovery directory, and its managed picotool download refuses root. Membership in the serial-port group `dialout` alone does not grant BOOTSEL USB access. If programming still fails, use the checks below. A host permission error does not require erasing the Pico.

### Check Linux BOOTSEL access

For a normal terminal installation, the installer first tries to read the selected Pico as your ordinary user. If picotool reports a USB-access error, it offers **Allow sudo for picotool USB operations?** Accept to let sudo run only picotool. Sudo may ask for your login password; the installer does not read or save it. Use a local login account with sudo rights.

The installer checks the same Pico again before continuing. Downloads, private backups, transaction records, saved-settings checks, and postboot verification remain part of the normal installation. The backup files stay owned by your ordinary user. A sudo refusal or failed device check stops the operation before programming. Failed programming commands are never automatically retried with sudo.

Add `--sudo-picotool` to an install, upgrade, recover, or erase command to allow this access check without the extra consent question. Sudo can still ask for its password. This option requires a Linux terminal; it is unavailable to the imported WsprryPi installer, unattended runs, and `--json-only`. It does not install sudoers or udev rules. Automatic [serial-access repair](#check-running-firmware-serial-access) separately adds `dialout` membership when needed.

Discovery can list a Pico even when your account cannot open its USB programming connection. If picotool reports **No accessible RP-series devices in BOOTSEL mode**, check access before retrying installation:

1. Connect only the intended Pico. Hold **BOOTSEL** while reconnecting its USB data cable, then release the button. Run `bash install_usb.sh discover` and check that the listed mode is **BOOTSEL**. Copy its USB serial number exactly.
2. Find the full picotool executable path in the installer's error message. In the command below, replace `/absolute/path/to/picotool` with that path and `SERIAL` with the serial from discovery. Keep the quotation marks around the path:

   ```sh
   "/absolute/path/to/picotool" info -a --ser SERIAL
   ```

   This command reads device information without programming flash. Keep the complete output. If it works, your account can access the selected Pico; use the installer's actual error to identify the failing operation rather than changing permissions.

3. If the information command fails, run the same command once with `sudo` before the quoted path. This administrator check applies only to `picotool info`, **not to the installer**. If it works only with `sudo`, return to the permission setup above: check the rule installation, log out and back in, confirm `plugdev` appears in `id -nG`, and reconnect the Pico. Repeat the information command without `sudo` to confirm the fix.
4. If both attempts fail, run the information command without `--ser SERIAL`. If that lists a device, compare its serial with discovery and correct the command. If it still finds no accessible device, confirm BOOTSEL again, try a known USB data cable and a direct USB port without a hub, and close other programming tools that may be using the Pico. Change one thing at a time and repeat the read-only check. If another high-bandwidth USB device is affected, try a different physical USB port or controller.

Once you can access the Pico as your ordinary user, return to the installer. If an earlier attempt printed a recovery command, use that command with its retained transaction instead of starting a new installation. Keep the error output and the results of these checks if you need further help; they show whether the problem is permissions, device selection, or USB access.

### Check running-firmware serial access

Picotool-only sudo grants BOOTSEL programming access. Your ordinary account still needs access to the running firmware's USB serial ports for settings checks and verification after restart. After the Pico restarts, keep it connected. The installer waits up to 40 seconds for the board and its serial port to become accessible, then checks the saved settings.

In an ordinary-user Linux terminal, a serial permission failure on a `dialout`-owned device triggers automatic access setup. The same repair applies to WsprryPi's protected Pico USB lock directory. The installer uses sudo to add your account to `dialout`, preserving other memberships, reports the change, and continues in a process with that group enabled. Sudo may ask for your login password. An account already listed in `dialout` needs only the process refresh. The installer keeps the same downloaded code and schema; an existing recovery transaction is resumed instead of repeating programming. No logout or separate command is needed for that run. Existing unrelated shells retain their previous groups. Imported, redirected, JSON-only, and unattended runs do not change group membership or request sudo for serial access.

If automatic setup is unavailable or fails, the error includes manual guidance. On Ubuntu and Debian-based systems, add your current login to the `dialout` group:

```sh
sudo usermod -aG dialout "$(id -un)"
```

Log out completely and log back in, then run `id -nG` and check for `dialout`. If an installation is awaiting verification, keep the Pico powered and use the printed recovery command from the new login. Do not bypass verification or erase the board to resolve a serial-port permission error. Other Linux distributions may use a different serial-port group; check the group shown by `ls -l` for the exact port in the error message.

## Picotool download and cleanup

The recommended installer also needs **picotool**, Raspberry Pi's USB programming utility, at **version 2.3 or newer within the 2.x series**, with USB support. It first checks for a compatible copy already on your computer, including one kept from an earlier installation. If it finds one, it reuses it without asking about downloads or cleanup.

Otherwise, it offers a verified official download for macOS, Linux ARM64, or Linux x86-64. Other computer architectures need a compatible picotool installed separately. You do not need to build picotool or install a software development kit (SDK) or compiler.

The Python, curl, and picotool requirements apply to the recommended installer. The manual Windows path uses a browser, PowerShell, and File Explorer.

Accept the picotool download prompt when installing or updating if you want the installer to supply it. The download uses the reviewed **2.3.1** package from [Raspberry Pi's SDK tools release](https://github.com/raspberrypi/pico-sdk-tools/releases/tag/v2.3.1-0), checks its size and SHA-256 before execution, and keeps its support files alongside the executable. It does not change system tools or `PATH`. To use your own executable, add `--picotool /absolute/path/to/picotool`.

After the operation, the installer offers cleanup only if it downloaded picotool during that run. Declining cleanup keeps one reusable private package under `~/.cache/wsprrypico-usb/tools`; later runs reuse it without download or cleanup questions. Cleanup keeps firmware backups and transaction records. The installer retains the tool for an unfinished update or an uncertain recovery record, even if you request removal. This keeps the printed recovery command usable.

For unattended use, provide `--device SERIAL` and explicitly allow downloading with `--download-picotool`. `--yes` confirms programming; it does not approve tool downloads. Choose `--tool-cleanup keep` or `--tool-cleanup remove` to skip the cleanup question. Without a terminal, or with `--json-only`, the default keeps downloaded tools. For example:

```sh
bash install_usb.sh upgrade --branch devel --device SERIAL \
  --board pico2_w --yes --download-picotool --tool-cleanup remove
```

The bootstrap removes its temporary files on exit. A deliberately downloaded `install_usb.sh`, saved image bundles, and private firmware backups remain yours to retain; tool cleanup does not remove them. Firmware transactions and backups follow the separate [retention and recovery policy](maintain.md#usb-update-backups-and-recovery).

## Check an image without programming

```sh
bash install_usb.sh plan --branch devel --output ./pico-firmware-bundle
```

The output directory must be new. Confirm the returned version, full source revision, and manifest. The saved verified bundle can be used offline with `--bundle ./pico-firmware-bundle` in place of `--branch devel`. A checksum verifies integrity; it is not a signature. The ordinary download uses anonymous HTTPS. If GitHub reports a rate limit, wait until the reported UTC retry time; the installer does not substitute another image or branch.

## Other firmware selectors

The `devel` segment in the launcher URL selects the installer source. `--branch devel` selects the latest published development firmware, and `--version VERSION` selects one exact compatible bundle. A request that fails verification stops without choosing a different image.

For destructive erase, see [Recovery and reset](maintain.md#recovery-and-reset).

### Use local installer files

The launcher is the small script that downloads and starts the installer. It downloads the installer from GitHub by default, even when local installer files are present. To use local files explicitly, run `bash install_usb.sh --local-installer discover`, or replace `discover` with the intended operation and its options. Place `--local-installer` before the operation. Keep `usb_installer.py` and `ci/release-manifest-2.schema.json` beside the saved launcher, from the same source revision. Missing local files stop the command with an error. The local option requires a saved launcher; commands piped directly to Bash use GitHub downloads.


### Direct BOOTSEL upgrades

For a Pico with the current History storage layout, connect the board in BOOTSEL and use the shared installer with the exact candidate bundle. Supply the private transaction from a previous settings-preserving upgrade that completed flash verification and failed during postboot verification:

```sh
python3 scripts/usb_installer.py upgrade --branch devel --device SERIAL --board pico2_w --yes --local-bundle NEW_BUNDLE --from-transaction /absolute/path/to/transaction.json --source-checkout /path/to/Pico.git
```

The installer checks the serial, USB port, actual installed image, reserved flash and separate History digest against the retained evidence. After programming, it verifies flash, reads the new application and compares saved settings with the retained preflight. Keep the previous transaction and both firmware bundles. The new transaction has its own receipt.

If there is no retained snapshot, supply `--installed-bundle OLD_BUNDLE` in place of `--from-transaction`. The complete reserved-flash comparison then provides the preservation baseline. Postboot checks still require the candidate’s identity, readable settings, disabled schedules and idle output before releasing the verification hold. The application never needs to supply a pre-upgrade USB snapshot on either BOOTSEL path. Use `--bundle` for a public candidate or `--local-bundle` for a developer candidate. An optional local Git checkout supplies source ancestry for unpublished revisions.
