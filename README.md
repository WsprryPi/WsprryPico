# WsprryPico

WsprryPico turns a **Raspberry Pi Pico 2 W**, with its RP2350 processor, into a radio beacon. Configure it in its browser controls or manage its settings and native schedules from **WsprryPi**, a controller running on a Raspberry Pi. The Pico runs its saved schedules independently.

It supports **WSPR**, **QRSS**, **FSKCW**, and **DFCW**. The authenticated Pico control API also supports finite test tones for bench work. The RP2350 executes and times each transmission locally.

The standard firmware can transmit from a Pico GPIO pin or from the CLK0 output of a compatible Si5351 module. Choose the output under **Radio pins** on the Pico or in WsprryPi’s hardware settings. The project tested a QRP Labs Rev. 6 module with a 25 MHz temperature-compensated oscillator (TCXO). A compatible module from another manufacturer can use the same settings and wiring. Standard firmware accepts a 25 or 27 MHz active oscillator into XA or a 25 or 27 MHz crystal across XA/XB with a 6, 8, or 10 pF internal load. See the [Si5351 settings and wiring](https://wsprrypico.readthedocs.io/en/devel/configure.html#si5351-output-settings).

For operation without Internet access, you can set the Pico’s clock from your phone or connect a GPS receiver. The receiver sends UTC and position over a serial connection. A separate one-pulse-per-second (PPS) signal marks the start of each second. Once you verify which second each pulse marks for your receiver, you can use GPS for timing and enable automatic frequency correction under **Radio pins**.

For direct GPIO output, the Pico uses GPS pulses to measure its own oscillator error. To correct the Si5351 output, also connect the module’s CLK2 output back to Pico pin GP7 so the Pico can measure the module’s clock against GPS. Without GPS, the same connection lets the Pico compare the two clocks. If you know the module’s accuracy and enter its uncertainty in the settings, the Pico can use it to reduce drift after you set the time from your phone. See the [time and calibration guide](https://wsprrypico.readthedocs.io/en/devel/reference/time.html) for setup and accuracy limits.

## Getting started

The [operator manual on Read the Docs](https://wsprrypico.readthedocs.io/en/devel/) covers hardware, installation, configuration, and operation. Its source and documentation builds are in [WsprryPico-Docs](https://github.com/WsprryPi/WsprryPico-Docs).

You need a **Pico 2 W**, a USB **data** cable, a reliable USB power supply, and a suitable RF path. Other Pico models are not supported. The USB firmware installer requires **macOS or native Linux**. Standalone browser control uses a compatible personal **2.4 GHz Wi-Fi network** or the Pico’s protected field Wi-Fi; an authenticated AP browser can supply time without Internet. WsprryPi can configure and control the Pico over USB without Pico Wi-Fi.

**The RF output is unfiltered.** Read the [output and band limits](https://wsprrypico.readthedocs.io/en/devel/reference/output.html) before connecting an antenna, and use appropriate filtering, attenuation, and a suitable load.

- [Prepare the hardware](https://wsprrypico.readthedocs.io/en/devel/start.html).
- [Install or update firmware](https://wsprrypico.readthedocs.io/en/devel/install.html).
- [Connect to the Pico](https://wsprrypico.readthedocs.io/en/devel/connect.html), [configure the station](https://wsprrypico.readthedocs.io/en/devel/configure.html), and [make a first transmission](https://wsprrypico.readthedocs.io/en/devel/operate.html#your-first-wspr-transmission).
- [Manage the Pico and its schedules from WsprryPi](https://wsprrypico.readthedocs.io/en/devel/wsprrypi.html).
- [Get support or report a bug](https://wsprrypico.readthedocs.io/en/devel/support.html).
- [Troubleshoot a problem](https://wsprrypico.readthedocs.io/en/devel/troubleshoot.html) or [maintain and recover the Pico](https://wsprrypico.readthedocs.io/en/devel/maintain.html).

## Development and contribution

`devel` is the default branch for active development and prereleases. `main` is absent during prerelease development and can be recreated when stable `1.0.0` is ready. Release tags identify exact released versions.

For build instructions and contributor information, see:

- [Development guide](engineering/development/README.md)
- [Contributing](CONTRIBUTING.md)
- [Security reporting](SECURITY.md)
- [Third-party notices](THIRD_PARTY_NOTICES.md)

The [MIT License](LICENSE.md) applies to original contributions.

Maintainers can [prepare verified firmware now and publish the same bytes later](engineering/development/prepared-publication.md), independently or through coordinated WsprryPi release orchestration.
