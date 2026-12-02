# WsprryPico

WsprryPico turns a **Raspberry Pi Pico 2 W** into a standalone amateur radio beacon. Set up your station in a browser and schedule WSPR transmissions or slow Morse messages (QRSS, FSKCW, or DFCW). Once you save a schedule and the Pico has valid time, it runs that schedule itself. You can close the browser.

**[RC4 firmware and release notes](https://github.com/WsprryPi/WsprryPico/releases/tag/v1.0.0-rc.4)** · **[RC4 operator handbook](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/)** · **[Development handbook](https://wsprrypico.readthedocs.io/en/devel/)**

## Set up your first beacon

1. **Prepare the RF output.** The default output is GPIO pin GP2. You can also use CLK0 on a compatible Si5351 module. Both outputs are unfiltered. Before connecting an antenna, check the operating band and choose suitable filtering, attenuation, and a load. [Hardware and wiring](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/start.html#hardware-connections) · [RF output and band limits](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/reference/output.html)
2. **Install the firmware.** Use a USB data cable, reliable USB power, and a Mac or native Linux computer to run the verified installer. For a first installation, hold the onboard **BOOTSEL** button while plugging in the Pico, then release it. The handbook also covers manual UF2 installation from Windows. [Installation guide](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/install.html)
3. **Open Station Control.** Join the Pico’s setup Wi-Fi from a phone or computer and follow the prompts to connect the Pico to your personal 2.4 GHz Wi-Fi network. If you run WsprryPi on a Raspberry Pi, you can manage the Pico over USB with its Wi-Fi turned off. [Connect to your Pico](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/connect.html) · [Use with WsprryPi](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/wsprrypi.html)
4. **Make a first WSPR transmission.** Enter your callsign, grid locator, reported power, and dial frequency. Check that the Pico has UTC time, then enable the schedule, observe one transmission, and stop the schedule after the trial. [Configure your station](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/configure.html) · [First WSPR transmission](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/operate.html#your-first-wspr-transmission)

## If your Pico is already running

- **Upgrade and keep your settings.** Leave the Pico running and use the installer’s `upgrade` operation. For RC3 to RC4, the handbook gives the exact command and explains when to omit `--initialize-history-storage`. [RC3-to-RC4 upgrade](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/install.html#upgrade-from-rc3-to-rc4)
- **Set up a Si5351.** Under **Radio pins**, select the output engine and the reference fitted to your module. Standard firmware supports 25 MHz and 27 MHz references. The guide covers external oscillators, crystal load settings, and wiring. [Si5351 setup](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/configure.html#si5351-output-settings)
- **Operate away from the internet.** Connect to the Pico’s protected field Wi-Fi and set UTC from your phone, or use a GPS receiver with serial UTC and a pulse-per-second signal. For Si5351 frequency correction, the guide also describes the CLK2-to-GP7 loopback. [Time and calibration](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/reference/time.html)
- **Recover access or diagnose a problem.** Start with the symptom in the handbook. If you need to report it, include the firmware version and what you observed. [Troubleshooting](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/troubleshoot.html) · [Recovery](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/maintain.html) · [Support](https://wsprrypico.readthedocs.io/en/v1.0.0-rc.4/support.html)

## For contributors

Firmware development takes place on `devel`. The handbook source lives in [WsprryPico-Docs](https://github.com/WsprryPi/WsprryPico-Docs). See the [development guide](engineering/development/README.md), [contribution guidelines](CONTRIBUTING.md), [release procedure](engineering/development/prepared-publication.md), and [security reporting instructions](SECURITY.md).

Original contributions use the [MIT license](LICENSE.md). See the [third-party notices](THIRD_PARTY_NOTICES.md) for dependency and asset attribution.
