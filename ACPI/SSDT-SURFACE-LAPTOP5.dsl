/*
 * Surface Laptop 5: the Surface devices for macOS.
 *
 * The firmware defines the Surface Aggregator Module (SAM) and the devices around it in an
 * SSDT with the OEM table id "SsdtSurf", which is not present when macOS boots through
 * OpenCore. This table re-creates the parts BigSurface uses:
 *
 *   \_SB.SSH  -> BSSH  MSHW0084  SAM: UART \_SB.PC00.UA00 at 4 Mbaud, 8N1, hardware flow
 *                                control, wake interrupt on GPIO 0xAE
 *   \_SB.WSID -> BHUB  MSHW0350  SAM platform hub, BigSurface reads the model from it
 *   \_SB.MSBT -> BBTN  MSHW0040  power and volume buttons
 *
 * The values are copied from the Surface Laptop 5 SsdtSurf. Each device only shows up in
 * macOS, and stays off if the firmware's device exists, or SSHM from BigSurfacePlus'
 * SSDT-SAM (use one of the two tables, not both).
 */
DefinitionBlock ("", "SSDT", 2, "BIGSUR", "SURFLP5", 0x00001000)
{
    External (_SB_.GPI0, DeviceObj)
    External (_SB_.PC00.UA00, DeviceObj)
    External (_SB_.SSH_, DeviceObj)
    External (_SB_.SSHM, DeviceObj)
    External (_SB_.WSID, DeviceObj)
    External (_SB_.MSBT, DeviceObj)

    Scope (\_SB)
    {
        Device (BSSH)
        {
            Name (_HID, "MSHW0084")
            Name (_UID, One)
            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin") && !CondRefOf (\_SB.SSH) && !CondRefOf (\_SB.SSHM))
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

        Device (BHUB)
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

        Device (BBTN)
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

            // GpioInt and GpioIo for the power, volume up and volume down buttons, in that order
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
    }
}
