/*
 * macOS-only root hub ports for the Surface Pro 11 (Intel) PCH xHCI (00:14.0).
 *
 * The DSDT declares \_SB.PC00.XHCI.RHUB.HSxx, USRx and SSxx only inside
 * module-level If (PU2C/PU3C) blocks. macOS skips module-level code ("Unsupported
 * module-level executable opcode 0x70"), so its RHUB has no ports and the
 * firmware SsdtPld table fails to load. Declare the ports here under new names,
 * visible only to macOS so that Linux and Windows keep the firmware's devices.
 *
 * Addresses follow the DSDT with PU2C = 6 and PU3C = 2 (SsdtPld describes
 * HS01-HS06; Linux reports 8 USB 2 ports and 2 USB 3 ports): HS01-HS06 at 1-6,
 * USR1-USR2 at 7-8 (USRA), SS01-SS02 at 9-10 (SSPA). _UPC values are copied
 * from SsdtPld; USR ports are marked not connectable.
 */
DefinitionBlock ("", "SSDT", 2, "BIGSRF", "XhciPort", 0x00001000)
{
    External (_SB_.PC00.XHCI.RHUB, DeviceObj)

    Scope (\_SB.PC00.XHCI.RHUB)
    {
        Method (DSTA, 0, NotSerialized)
        {
            If (_OSI ("Darwin")) { Return (0x0F) }
            Return (Zero)
        }

        Device (PH01)
        {
            Name (_ADR, One)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { 0xFF, 0x09, Zero, Zero })
        }

        Device (PH02)
        {
            Name (_ADR, 0x02)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { 0xFF, 0x09, Zero, Zero })
        }

        Device (PH03)
        {
            Name (_ADR, 0x03)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { 0xFF, 0xFF, Zero, Zero })
        }

        Device (PH04)
        {
            Name (_ADR, 0x04)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }

        Device (PH05)
        {
            Name (_ADR, 0x05)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }

        Device (PH06)
        {
            Name (_ADR, 0x06)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }

        Device (PR01)
        {
            Name (_ADR, 0x07)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }

        Device (PR02)
        {
            Name (_ADR, 0x08)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }

        Device (PS01)
        {
            Name (_ADR, 0x09)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { 0xFF, 0xFF, Zero, Zero })
        }

        Device (PS02)
        {
            Name (_ADR, 0x0A)
            Method (_STA, 0, NotSerialized) { Return (DSTA ()) }
            Name (_UPC, Package (0x04) { Zero, 0xFF, Zero, Zero })
        }
    }
}
