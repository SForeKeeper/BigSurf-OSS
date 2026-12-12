/*
 * macOS-only CMOS RTC for the Surface Pro 11 (Intel).
 *
 * Firmware declares no PNP0B00 or ACPI000E device; Linux registers the RTC
 * without a PNP device. AppleRTC needs one. Derived from OpenCorePkg
 * Docs/AcpiSamples/SSDT-RTC0, with the LPC bridge at \_SB.PC00.LPCB.
 */
DefinitionBlock ("", "SSDT", 2, "BIGSRF", "RTC0", 0x00001000)
{
    External (_SB_.PC00.LPCB, DeviceObj)

    Scope (_SB.PC00.LPCB)
    {
        Device (RTC0)
        {
            Name (_HID, EisaId ("PNP0B00"))
            Name (_CRS, ResourceTemplate ()
            {
                IO (Decode16, 0x0070, 0x0070, 0x01, 0x08, )
                IRQNoFlags () {8}
            })
            Method (_STA, 0, NotSerialized)
            {
                If (_OSI ("Darwin")) { Return (0x0F) }
                Return (Zero)
            }
        }
    }
}
