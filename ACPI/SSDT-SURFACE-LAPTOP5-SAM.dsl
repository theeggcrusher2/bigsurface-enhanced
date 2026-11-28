/*
 * Fallback for the Surface Laptop 5 when macOS does not get the firmware's "SsdtSurf" table.
 *
 * SsdtSurf defines the Surface Aggregator Module (SAM) device \_SB.SSH (MSHW0084), the buttons
 * \_SB.MSBT (MSHW0040) and the platform hub \_SB.WSID (MSHW0350). Without them BigSurface has
 * nothing to attach to and does not load.
 *
 * Only add this table (OpenCore ACPI -> Add) after the check in the README's troubleshooting
 * section showed that SsdtSurf is missing under macOS. Each device below still switches itself
 * off outside macOS and when the firmware's original device exists.
 *
 * The resources are copied from the Surface Laptop 5 SsdtSurf table. Other models use other
 * pins and UARTs: take the values from your own SsdtSurf (dump it from Linux with acpidump).
 */
DefinitionBlock ("", "SSDT", 2, "BIGSUR", "SAMFALLB", 0x00001000)
{
    External (_SB_.GPI0, DeviceObj)
    External (_SB_.PC00.UA00, DeviceObj)
    External (_SB_.SSH_, DeviceObj)
    External (_SB_.MSBT, DeviceObj)
    External (_SB_.WSID, DeviceObj)

    Scope (\_SB)
    {
        // Surface Aggregator Module, 4 Mbaud on UART UA00, wake-up interrupt on GPIO 0xAE
        Device (BSSH)
        {
            Name (_HID, "MSHW0084")
            Name (_UID, One)
            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin") && !CondRefOf (\_SB.SSH))
                {
                    Return (0x0F)
                }

                Return (Zero)
            }

            Name (_CRS, ResourceTemplate ()
            {
                UartSerialBusV2 (0x003D0900, DataBitsEight, StopBitsOne,
                    0xC0, LittleEndian, ParityTypeNone, FlowControlHardware,
                    0x0040, 0x0040, "\\_SB.PC00.UA00",
                    0x00, ResourceConsumer, , Exclusive,
                    )
                GpioInt (Edge, ActiveHigh, SharedAndWake, PullNone, 0x0000,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x00AE
                    }
            })
        }

        // Power and volume buttons
        Device (BMBT)
        {
            Name (_HID, "MSHW0040")
            Name (_UID, One)
            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin") && !CondRefOf (\_SB.MSBT))
                {
                    Return (0x0F)
                }

                Return (Zero)
            }

            Name (_CRS, ResourceTemplate ()
            {
                GpioInt (Edge, ActiveBoth, SharedAndWake, PullNone, 0x0000,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0003
                    }
                GpioIo (Shared, PullNone, 0x0000, 0x0000, IoRestrictionInputOnly,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0003
                    }
                GpioInt (Edge, ActiveBoth, Shared, PullNone, 0x0000,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0143
                    }
                GpioIo (Shared, PullNone, 0x0000, 0x0000, IoRestrictionInputOnly,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0143
                    }
                GpioInt (Edge, ActiveBoth, Shared, PullNone, 0x0000,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0147
                    }
                GpioIo (Shared, PullNone, 0x0000, 0x0000, IoRestrictionInputOnly,
                    "\\_SB.GPI0", 0x00, ResourceConsumer, ,
                    )
                    {
                        0x0147
                    }
            })
        }

        // SAM platform hub, BigSurface reads the model from its id
        Device (BWSD)
        {
            Name (_HID, "MSHW0350")
            Name (_UID, One)
            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin") && !CondRefOf (\_SB.WSID))
                {
                    Return (0x0F)
                }

                Return (Zero)
            }
        }
    }
}
