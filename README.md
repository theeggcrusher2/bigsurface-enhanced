# BigSurface
The name comes from macOS Big Sur.
Big Sur + Surface -> Big Surface (LOL)

PS : If you have a better name, please let me know.

**A proposition for a fully intergrated kext for all Surface related hardwares**

## How to install

You will need to first **DELETE** all the original **VoodooI2C** kexts including its plugins (all of them), **SMCBatteryManager.kext**, **SMCLightSensor.kext** and **SSDT_ALS0.aml**, then add BigSurface and SSDT-SURFACE.aml into opencore's `config.plist` in the order specified as below. Keep VirtualSMC's **SMCProcessor.kext**: the CPU temperatures in iStat Menus, Stats etc. come from it, BigSurface adds the battery, fan and SAM sensors<img width="897" alt="截屏2023-02-09 23 22 47" src="https://user-images.githubusercontent.com/18528518/217953005-a00e42ff-39c5-44f8-90e9-4e8efba6b1ea.png">

BigSurface bundles its own copies of VoodooGPIO (`org.coolstar.VoodooGPIO`) and VoodooSerial
(I2C + UART). Do not load another VoodooGPIO next to it.

### Newer models: check that macOS sees the Surface devices
The firmware defines the Surface devices (`MSHW0084` for SAM, the platform hub such as `MSHW0350`, `MSHW0040` for the
buttons) in an SSDT with the OEM table id `SsdtSurf`. On the Surface Laptop 5 that table is not present when macOS boots
through OpenCore, so BigSurface has nothing to attach to and does not load. Check with
`ioreg -lw0 | grep -o '"name" = <"MSHW[0-9]*">' | sort -u`; if `MSHW0084` is missing:

- **Surface Laptop 5:** add [`ACPI/SSDT-SURFACE-LAPTOP5.aml`](ACPI/SSDT-SURFACE-LAPTOP5.aml) under `ACPI → Add`. It
  re-creates these devices for macOS only and keeps each one off when the firmware's device exists. It replaces
  `SSDT-SAM.aml` from BigSurfacePlus (use one of the two).
- **Other models:** start from [`ACPI/SSDT-SURFACE-LAPTOP5.dsl`](ACPI/SSDT-SURFACE-LAPTOP5.dsl) and put in your own
  values. In Linux, dump the tables with `sudo acpidump -b`, decompile them with `iasl -d *.dat` and open the SSDT
  that contains `MSHW0084`. Copy the `UartSerialBusV2` and `GpioInt` resources of `MSHW0084` and the `_CRS` of
  `MSHW0040`. The baud rate in the firmware's `UartSerialBusV2` is a placeholder that `_INI` overwrites, take it from
  `PSBR` (usually `0x003D0900`, 4 Mbaud) instead. The platform hub's id is in
  `cat /sys/bus/acpi/devices/MSHW*/hid`.

## Which Surface series are supported ?
The Surface Aggregator Module (SAM) is reached through an Intel LPSS UART. Check the UART device id in Windows
(Device Manager → *Intel(R) Serial IO UART Host Controller* → Hardware Ids):

| Platform | UART ids | Models |
|---|---|---|
| Sunrise Point (Skylake / Kaby Lake) | `9d27` `9d28` `9d66` | Surface Pro 4, 5, 6, Book 2, Laptop 1, 2 |
| Ice Lake | `34a8` `34a9` `34c7` | Surface Pro 7, Laptop 3 (Intel), Book 3, Laptop Go 1 |
| Tiger Lake | `a0a8` `a0a9` `a0c7` `a0da`–`a0dd`, TGL-H `43a7`–`43a9` `43da` | Surface Laptop 4 (Intel), Pro 7+, Pro 8, Laptop Go 2, Laptop Studio |
| Alder Lake / Raptor Lake | `51a8` `51a9` `51c7`, `54a8` `54a9` `54c7`, `7aa8` `7aa9` `7adc` `7afe`, `7a28` `7a29` `7a5c` `7a7e` | Surface Laptop 5, Pro 9, Laptop Go 3, Laptop Studio 2 |
| Meteor Lake | `7e25` `7e26` `7e52` | Surface Laptop 6, Pro 10 |

Cannon Lake and Comet Lake UARTs are matched as well. The UART input clock (120 MHz up to Ice Lake, 100 MHz from Tiger Lake on)
is set per platform and the clock divider is computed from the baud rate in the ACPI `UartSerialBusV2` descriptor. When a
platform exposes more than one UART, the one named by that descriptor is used.

`34a8` is known to work well, `9d27` is usable but still produces some transmission errors. **Tiger Lake and newer have not been
tested on real hardware yet**, please report your results (a `log show --last boot --predicate 'sender == "BigSurface"'` dump helps).

The GPIO controllers (VoodooGPIO) are supported for Sunrise Point LP/H, Cannon Lake LP/H, Ice Lake LP, Tiger Lake LP/H
(`INT34C5`, `INT34C6`), Alder Lake / Raptor Lake P (`INTC1055`), Alder Lake S / Raptor Lake S (`INTC1056`, `INTC1085`),
Alder Lake N (`INTC1057`) and Meteor Lake P (`INTC1083`, `INTC105E`). The I2C controllers are supported from Sunrise Point up
to Meteor Lake (see `Dependencies/VoodooSerial/README.md`).

The Surface Laptop 3/4 15" with AMD CPUs are not supported, their SAM is connected to an AMD UART.

## What works
- Surface Type Cover
  > The code is based on VoodooI2CHID.kext, but added **integrated and hot pluggable touchpad&keyboard support**.
- Buttons
  > Power/VolumeUp/VolumeDown buttons all works properly
  > 
  > Like Linux, the button state is read from its GPIO pin. Where the pin is not seen to change (reported on some models),
  > each edge toggles the state instead.
- Ambient Light Sensor
  > ACPI device name: ACSD, attached under I2C4. **ONLY SP7 and SL3 devices use this hardware** for other devices, you need to write your own driver and then make a pull request. I am happy to merge your driver in :)
- Battery status--Surface Serial Hub
  > UART driver as well as MS's SAM module driver are implemented. 
  > The battery trip point is armed at the design warning capacity, so SAM reports a low battery in time.
  > Like Linux, the battery information is read again when SAM reports a change, and a battery that does not report its
  > last full capacity uses the design capacity instead.
  > **TODO**: support dual batteries for SB3.
- Performance mode
  > Not changed unless you ask for it: SAM keeps the profile it has (Windows' last setting). Set it at runtime with
  > `ioio -s SurfaceBatteryDriver PerformanceMode 3`, or add `PerformanceMode` to the `Surface Battery` personality.
  > The last value set is restored after waking up.
  > On models with a SAM controlled fan (Surface Laptop 5/6, Pro 9 and later) the matching fan profile is set as well,
  > like Linux `surface_platform_profile` does.
- Fan speed and thermal sensors (Surface Laptop 5/6, Pro 9 and later)
  > For monitoring apps (iStat Menus, Stats, Macs Fan Control, HWMonitorSMC2) the fan is SMC fan 0: `F0Ac` is its speed,
  > `F0Mn` is 0 and `F0Mx` starts at 6000 rpm (`FanMaxRPM`) and grows with the fastest speed seen, because SAM, like
  > Linux' `surface_fan`, only reports the current speed. The fan cannot be controlled, SAM sets it from the performance
  > mode, so the keys are read-only.
  > 
  > Every SAM thermal sensor that can be read is an SMC key. SAM only names them (`I_RTS1`…`I_RTS8`), it does not say
  > where they are, so they are "Thermal Zone" keys `TZ0C`, `TZ1C`, … by default (shown by Stats and iSMC). To show a
  > sensor under another key, e.g. one your app labels, map its name in `ThermalSensorKeys` (see Configuration). The
  > mapping in use is shown as `Thermal Sensor SMC Keys` on `SurfaceBatteryDriver`, the readings as `Temperatures (0.1 C)`.
  > The sensors are read every 3 s while an app reads their keys and every 30 s otherwise, SAM also carries the keyboard
  > and touchpad. The battery temperature (`TB0T`) is only published on models that have a battery sensor.
- Keyboard & touchpad through SAM (Surface Laptop 3–6, Laptop Studio, Book 3, Pro 8 and later)
  > Works on the Laptop 3 and 5, all keys and gestures are recognised properly. The other models use the same SAM HID
  > devices (the Laptop Studio at target 1, see `SAMFeatures`). The touchpad reports palms (the confidence bit) and its
  > buttons by usage, like upstream VoodooI2CHID. The Laptop Studio 2 touchpad is not connected to SAM.
  > 
  > On the Pro 8 and later the Type Cover has to be attached when the system starts, detaching and re-attaching it is not
  > handled yet (Linux does it with the KIP hub).
  > 
  > Touches that start within `QuietTimeAfterTyping` (400 ms) after a key press are ignored until they are lifted,
  > like libinput's disable-while-typing, so palms do not move the pointer while typing. A touch that was already
  > there carries on. Set it in the `Surface Touchpad HID Event Driver` personality of BigSurfaceHIDDriver, 0 turns it off.
  > 
  > Known issue: neither keyboard nor touchpad can wake up the system.
- Touch Screen & Stylus Yes, this also works :)
  > The code is ported from linux, including `mei` and surface-linux's `ipts` & `iptsd` drivers.
  > 
  > 10 finger touch & stylus
  > 
  > **Important**: need a SSDT patch (SSDT-SURFACE) and a user-space daemon ([IPTSDaemon](https://github.com/Xiashangning/IPTSDaemon)) to work with.
  >
  > Only devices up to Ice Lake (Surface Pro 4–7, Book 1–3, Laptop 3) expose the touch screen through the Management Engine.
  > From Tiger Lake on (Surface Laptop 4 and later, Pro 7+ and later) it is attached to the Intel Touch Host Controller (ITHC),
  > which is not supported yet. Linux supports it with [ithc](https://github.com/quo/ithc-linux).
  
Possible values for Performance mode are:

      State              Value
      
    Recommended          0x01
    
    Battery Saver        0x02 (Only in battery mode)
    
    Better Performance   0x03
    
    Best Performance     0x04

## Configuration
These properties can be changed in the IOKit personalities of `BigSurface.kext/Contents/Info.plist`:

| Personality | Property | Default | Meaning |
|---|---|---|---|
| Surface Battery | `PerformanceMode` | (unset) | Platform profile, see above. Unset leaves SAM's profile alone |
| Surface Battery | `FanMaxRPM` | 6000 | Initial `F0Mx` (fan maximum) for monitoring apps, it grows with the fastest speed seen |
| Surface Battery | `ThermalSensorKeys` | (unset) | Dictionary from SAM sensor name to SMC key, e.g. `I_RTS1` → `Ts0P`. Keys have 4 characters and start with `T`; sensors not listed are `TZnC` |
| Surface Serial Hub | `SAMFeatures` | (detected) | Override the optional SAM functions of unknown models, a sum of: `0x01` battery, `0x02` performance mode, `0x04` fan profile, `0x08` fan speed, `0x10` thermal sensors, `0x20` legacy keyboard (Laptop 1/2), `0x40` HID keyboard, `0x80` HID touchpad, `0x100` HID devices at target 1 (Laptop Studio). A Laptop 5 is `0xDF`. Unknown models get `0xC3` |

In `VoodooSerial.kext/Contents/Info.plist`, `UARTPolling` (boolean) on the UART personality makes the UART polled instead of
interrupt driven, see VoodooSerial's README.

The model is detected from the ACPI id of the SSAM platform hub (e.g. `MSHW0250` for the Surface Laptop 4) and shown as
`Surface Model` on `SurfaceSerialHubDriver` in IORegistryExplorer.
    
## TODO
- Cameras                            Impossible so far
  > ACPI devices: CAMR,CAMF,CAM3(infrared camera)
  > 
  > Corresponding device id: OV8865,OV5693,OV7251
  > 
  > Even Linux failed to drive the cameras on SP7 (IPU4), SP6 and before (IPU3) might be possible but I do not have the device.
- Touch screen on Tiger Lake and later (Intel Touch Host Controller, see above)
  > Needs a port of [ithc](https://github.com/quo/ithc-linux): a PCI driver with DMA rings for the THC (Tiger Lake to
  > Meteor Lake ids `a0d0`/`a0d1`, `43d0`/`43d1`, `51d0`/`51d1`, `7ad8`/`7ad9`, `7a58`/`7a59`, `7e49`/`7e4b`) that feeds
  > the touch data to IPTSDaemon like the Management Engine path does for the older models. It has to be developed on
  > the hardware.

## Important
Surface Pro 7 and Book 3 seem to have issues for macOS to recognize properly the battery in System Preferences. PM Profile in FACP is tablet not laptop.

Thus, an ACPI patch is needed:

```
Table Signature: 46414350
Find: 00080900 B2000000 F0F1
Replace: 00020900 B2000000 F0F1
```

Thanks to @he1833

The lid only wakes the system if its GPE is enabled as a wake source, which Linux does with `surface_gpe`.
The lid GPEs are `_L17` (Pro 4, Book 1/2), `_L4F` (Pro 5/6), `_L4D` (Pro 7, Book 3, Laptop 3), `_L4B` (Pro 8, Laptop 4 Intel,
Laptop Studio) and `_L57` (Laptop 1/2). If lid wake does not work, point the `_PRW` of the lid device at that GPE in an SSDT.

## Changes in 1.3.1
- Thermal sensors and the fan range as SMC keys, so iStat Menus, Stats and Macs Fan Control show them (Macs Fan Control
  showed 65535 as the fan's minimum and maximum: there were no `F0Mn`/`F0Mx` keys); `TB0T` only where the battery
  temperature is known
- Keyboard and touchpad are published before the thermal sensors are probed; probing sensors SAM lists but never answers
  for (the Laptop 5's `I_VTS` sensors) took several seconds each before keyboard and touchpad came up
- Disable-while-typing for the SAM keyboard and touchpad: `QuietTimeAfterTyping` was configured but nothing told the
  touchpad about key presses (upstream relies on VoodooPS2). Unlike upstream, which drops all touchpad reports while
  typing and can leave a lifted finger stuck, only touches that start while typing are ignored
- Battery manufacturer and type are read from `_BIX` like Linux (System Information showed "XavierXia")
- Buttons: VoodooGPIO configures interrupt pads as inputs like Linux, so their level can be read; the button state is
  read from the pin once it is seen to change, an even number of edges at once is a whole press instead of none, and
  held buttons are released when going to sleep
- A system sleep while SAM was still being brought up could leave the system without keyboard and touchpad until reboot;
  requests from user space or IOHIDFamily during shutdown could dereference freed objects
- Lunar Lake dropped (it was untested and had no GPIO driver)

## Changes in 1.3.0
- Tiger Lake, Alder Lake, Raptor Lake and Meteor Lake support for the UART, I2C and GPIO controllers
- I2C controller code synced with upstream VoodooI2C (timings derived from the platform clock like Linux, FIFO depth read from
  the controller, interrupt fixes), VoodooGPIO synced with upstream (Tiger/Alder Lake tables, Intel/AMD split) plus Meteor Lake
- Surface Serial Hub rewritten around the Linux packet layer: length based frame parsing, one sequenced packet in flight,
  retransmission detection, event registrations restored after wake, and fixes for a use-after-free, a buffer overflow and
  several races between requests and responses
- Surface Serial Hub timing like Linux: 1 s acknowledgement timeout with 3 tries, 3 s response timeout, at most 3 requests
  waiting for a response or acknowledgement, and requests that time out are sent again. A packet's timeout starts when it
  is sent, not while it waits behind others, so a slow packet no longer makes the next command run twice. Frames
  addressed to another target are ignored
- SAM's D0 exit/entry around sleep are only sent where the firmware asks for them (`_DSM` function 8, like Linux); the
  Laptop 5 does not
- Keyboard and touchpad events are registered unsequenced and at the device's target id, like Linux `surface_hid`. The
  model table says which models have a SAM keyboard/touchpad (Laptop 3–6, Laptop Studio 1/2, Book 3, Pro 8 and later), so
  the HID nub is no longer published on models without one, and a missing touchpad no longer stops the keyboard
- Battery: no more kernel panic when the driver stops, battery trip point, leak fixes; performance mode is validated, kept
  across sleep and also sets the fan profile where needed; fan speed and thermal sensors on Surface Laptop 5/6
- Battery like Linux `surface_battery`: replies are length checked, the battery information is read again on SAM's
  change event, the design capacity stands in for an unknown full capacity, unknown values are no longer converted as
  numbers, and a failed status request is retried after 5 s, then every 30 s, instead of replacing the battery with a fake
  full one for good. The status bits only have to report OK once, like Linux. Thermal sensors SAM lists but cannot read
  (the Laptop 5's virtual sensors) are left out. SAM's battery events can no longer be lost while an update is running,
  and an unknown design voltage can no longer cause a division by zero
- The performance mode is no longer forced to "Recommended" at start-up, SAM keeps its profile unless one is set
- Keyboard/touchpad reports are queued instead of overwriting each other when several arrive at once, and keep the time
  they arrived at, so a burst does not make the pointer or scroll speed jump
- The UART is interrupt driven. Where the interrupt does not work it falls back to polling every 1 ms instead of 5 ms;
  the slow poll dropped SAM frames during multi-finger touchpad gestures
- No timed waits at start-up: the serial hub starts SAM when the UART it needs is published instead of polling for it,
  and publishes the battery and keyboard/touchpad devices as soon as SAM answers (it waited 20 s). The SAM GPIO interrupt
  is no longer used, its handler only logged
- Touchpads that do not report their maximum contact count get 5 contacts instead of none
- VoodooInput updated to 1.1.7. Touchpad code synced with upstream VoodooI2CHID: palms (confidence bit) are passed on
  instead of moving the pointer, buttons are mapped by usage (a third button is no longer ignored), the Precision Touchpad
  Surface/Button switches are turned on, and the native engine is upstream's, except that palms are never picked as the
  thumb. Reports of a multi-report frame are taken in order: upstream's guess from the first contact id loses the
  remaining finger after the first of two is lifted
- Type Cover: key reports no longer go through the touch path (each key press re-sent the last touch frame), and the
  keyboard element list is released when the driver stops
- HID feature reports are bounded and errors are passed back to IOHIDFamily instead of being reported as success; the
  report descriptor is read once instead of being retried for 20 s
- `ACPI/SSDT-SURFACE-LAPTOP5`: the Surface devices the Laptop 5 firmware hides from macOS
- The dependency submodules are now part of this repository (`Dependencies/`), only MacKernelSDK is still a submodule

## If you like my project, please consider to star this project, thanks!
### If you appreciate my effort and would like to pay me a coffee, here is my PayPal address: `ritchiexia@163.com`
