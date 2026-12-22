/* wyseDOS fixed PC devices. ACPI 1.0, S0/S5 only; no suspend states advertised. */
DefinitionBlock ("dsdt.aml", "DSDT", 1, "WYSEDS", "WYSE3040", 1)
{
    /* PIIX4 S5 type 0, also used by SeaBIOS's APM shutdown outw(0x2000). */
    Name (\_S5, Package (4) { Zero, Zero, Zero, Zero })
#ifdef FENIX86_GUEST_LID
    Scope (\_GPE)
    {
        Method (_E00, 0, NotSerialized)
        {
            Notify (\_SB.LID0, 0x80)
        }
        Method (_E01, 0, NotSerialized)
        {
            Notify (\_SB, 0x00)
        }
        Method (_E02, 0, NotSerialized)
        {
            If (\_SB.AADD) { Notify (\_SB, 0x00) }
            Notify (\_SB.ADP0, 0x80)
        }
        Method (_E03, 0, NotSerialized)
        {
            Store (\_SB.BINF, Local0)
            Store (\_SB.BEVT, Local1)
#define BAT_NOTIFY(path, mask) If (And (Local0, mask)) { Notify (path, 0x81) } If (And (Local1, mask)) { Notify (path, 0x80) }
            BAT_NOTIFY (\_SB.BAT0, 0x01)
            BAT_NOTIFY (\_SB.BAT1, 0x02)
            BAT_NOTIFY (\_SB.BAT2, 0x04)
            BAT_NOTIFY (\_SB.BAT3, 0x08)
            BAT_NOTIFY (\_SB.BAT4, 0x10)
            BAT_NOTIFY (\_SB.BAT5, 0x20)
            BAT_NOTIFY (\_SB.BAT6, 0x40)
            BAT_NOTIFY (\_SB.BAT7, 0x80)
#undef BAT_NOTIFY
        }
    }
#endif
    Scope (\_SB)
    {
        // Older Windows already discover the fixed legacy SB16. An ACPI
        // duplicate competes for the same resources on Windows 2000.
        Name (SBPN, Zero)
        Method (_INI, 0, NotSerialized)
        {
            Store (Zero, SBPN)
            If (CondRefOf (\_OSI))
            {
                If (\_OSI ("Windows 2001")) { Store (One, SBPN) }
            }
        }
        Device (PCI0)
        {
            Name (_HID, EisaId ("PNP0A03"))
            Name (_UID, Zero)
            Name (_CRS, ResourceTemplate ()
            {
                WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
                               0, 0, 0, 0, 1)
                IO (Decode16, 0x0CF8, 0x0CF8, 1, 8)
                WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
                        0, 0, 0x0CF7, 0, 0x0CF8)
                WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
                        0, 0x0D00, 0xFFFF, 0, 0xF300)
                DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed,
                             NonCacheable, ReadWrite, 0, 0xA0000, 0xBFFFF, 0, 0x20000)
                DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed,
                             NonCacheable, ReadWrite, 0, 0xE0000000, 0xFEFFFFFF, 0, 0x1F000000)
            })
            /* The PIIX3 ISA bridge is PCI device 1, function 0. ACPI NT
             * enumerates these fixed devices from AML rather than relying
             * on the legacy BIOS keyboard path. */
            Device (ISA)
            {
                Name (_ADR, 0x00010000)
                Device (KBD)
                {
                    Name (_HID, EisaId ("PNP0303"))
                    Name (_STA, 0x0F)
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0060, 0x0060, 1, 1)
                        IO (Decode16, 0x0064, 0x0064, 1, 1)
                        IRQNoFlags () { 1 }
                    })
                }
                Device (SBAU)
                {
                    Name (_HID, EisaId ("PNPB003"))
                    // Mirror the firmware's Sound Blaster enable setting.
                    OperationRegion (SBST, SystemIO, 0x060C, 1)
                    Field (SBST, ByteAcc, NoLock, Preserve) { SBEN, 1 }
                    Method (_STA, 0, NotSerialized)
                    {
                        If (LAnd (\_SB.SBPN, SBEN)) { Return (0x0F) }
                        Return (Zero)
                    }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x0220, 0x0220, 1, 16)
                        IO (Decode16, 0x0330, 0x0330, 1, 2)
                        IO (Decode16, 0x0388, 0x0388, 1, 4)
                        IRQNoFlags () { 5 }
                        DMA (Compatibility, NotBusMaster, Transfer8) { 1 }
                        DMA (Compatibility, NotBusMaster, Transfer16) { 5 }
                    })
                }
                Device (FDC0)
                {
                    Name (_HID, EisaId ("PNP0700"))
                    OperationRegion (FDST, SystemIO, 0x060D, 1)
                    Field (FDST, ByteAcc, NoLock, Preserve) { FDMS, 2 }
                    Method (_STA, 0, NotSerialized)
                    {
                        If (FDMS) { Return (0x0F) }
                        Return (Zero)
                    }
                    Name (_CRS, ResourceTemplate ()
                    {
                        IO (Decode16, 0x03F2, 0x03F2, 1, 4)
                        IO (Decode16, 0x03F7, 0x03F7, 1, 1)
                        IRQNoFlags () { 6 }
                        DMA (Compatibility, NotBusMaster, Transfer8) { 2 }
                    })
                    Method (_FDE, 0, Serialized)
                    {
                        Store (Buffer (20) { 0, 0, 0, 0, 0, 0, 0, 0,
                                             0, 0, 0, 0, 0, 0, 0, 0, 2 }, Local0)
                        Store (FDMS, Local1)
                        Store (And (Local1, One), Index (Local0, Zero))
                        Store (ShiftRight (Local1, One), Index (Local0, 4))
                        Return (Local0)
                    }
                }
                Device (MOU)
                {
                    Name (_HID, EisaId ("PNP0F13"))
                    Name (_STA, 0x0F)
                    Name (_CRS, ResourceTemplate ()
                    {
                        IRQNoFlags () { 12 }
                    })
                }
            }
        }
#ifdef FENIX86_GUEST_LID
        /* A shared serialized method latches one complete pack snapshot. */
        OperationRegion (PCTL, SystemIO, 0x0612, 0x0E)
        Field (PCTL, ByteAcc, NoLock, Preserve)
        {
            ACST, 8, AADD, 8, BINF, 8, BEVT, 8,
            Offset (0x05), BSEL, 8,
            BS00, 8, BS01, 8, BS02, 8, BS03, 8,
            BS04, 8, BS05, 8, BS06, 8, BS07, 8
        }
        OperationRegion (BDAT, SystemIO, 0x0620, 52)
        Field (BDAT, DWordAcc, NoLock, Preserve)
        {
            Offset (0x04), BDES, 32, BFLL, 32, BTYP, 32, BDVL, 32,
            BWRN, 32, BLOW, 32, BGR1, 32, BGR2, 32,
            BST0, 32, BRAT, 32, BREM, 32, BVLT, 32
        }
        OperationRegion (BTRP, SystemIO, 0x0660, 32)
        Field (BTRP, DWordAcc, NoLock, Preserve)
        {
            BT00, 32, BT01, 32, BT02, 32, BT03, 32,
            BT04, 32, BT05, 32, BT06, 32, BT07, 32
        }
        Method (BDRD, 2, Serialized)
        {
            Store (Arg0, BSEL)
            If (Arg1)
            {
                Store (Package (4) { Zero, Zero, Zero, Zero }, Local0)
                Store (BST0, Index (Local0, 0))
                Store (BRAT, Index (Local0, 1))
                Store (BREM, Index (Local0, 2))
                Store (BVLT, Index (Local0, 3))
                Return (Local0)
            }
            Store (Package (13) {
                Zero, Zero, Zero, Zero, Zero, Zero, Zero, Zero, Zero,
                "Fenix86 battery", "", "", ""
            }, Local0)
            Store (BDES, Index (Local0, 1))
            Store (BFLL, Index (Local0, 2))
            Store (BTYP, Index (Local0, 3))
            Store (BDVL, Index (Local0, 4))
            Store (BWRN, Index (Local0, 5))
            Store (BLOW, Index (Local0, 6))
            Store (BGR1, Index (Local0, 7))
            Store (BGR2, Index (Local0, 8))
            Return (Local0)
        }
        Device (ADP0)
        {
            Name (_HID, "ACPI0003")
            Name (_PCL, Package (1) { \_SB })
            Method (_STA, 0, NotSerialized)
            {
                If (ACST) { Return (0x0F) }
                Return (Zero)
            }
            Method (_PSR, 0, NotSerialized)
            {
                If (LEqual (ACST, 2)) { Return (One) }
                Return (Zero)
            }
        }
#define BAT_DEVICE(name, slot, stat, trip) Device (name) { Name (_HID, EisaId ("PNP0C0A")) Name (_UID, slot) Method (_STA, 0, NotSerialized) { Return (stat) } Method (_BIF, 0, NotSerialized) { Return (BDRD (slot, Zero)) } Method (_BST, 0, NotSerialized) { Return (BDRD (slot, One)) } Method (_BTP, 1, NotSerialized) { If (LLessEqual (Arg0, 0x7FFFFFFF)) { Store (Arg0, trip) } } }
        BAT_DEVICE (BAT0, 0, BS00, BT00)
        BAT_DEVICE (BAT1, 1, BS01, BT01)
        BAT_DEVICE (BAT2, 2, BS02, BT02)
        BAT_DEVICE (BAT3, 3, BS03, BT03)
        BAT_DEVICE (BAT4, 4, BS04, BT04)
        BAT_DEVICE (BAT5, 5, BS05, BT05)
        BAT_DEVICE (BAT6, 6, BS06, BT06)
        BAT_DEVICE (BAT7, 7, BS07, BT07)
#undef BAT_DEVICE
        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            OperationRegion (LDST, SystemIO, 0x060E, 1)
            Field (LDST, ByteAcc, NoLock, Preserve) { PRES, 1, OPEN, 1 }
            Method (_STA, 0, NotSerialized)
            {
                If (PRES) { Return (0x0F) }
                Return (Zero)
            }
            Method (_LID, 0, NotSerialized) { Return (OPEN) }
        }
#endif
        Device (SYSR)
        {
            Name (_HID, EisaId ("PNP0C02"))
            Name (_CRS, ResourceTemplate ()
            {
                IO (Decode16, 0x0510, 0x0510, 1, 2)
#ifdef FENIX86_GUEST_LID
                IO (Decode16, 0x0600, 0x0600, 1, 128)
#else
                IO (Decode16, 0x0600, 0x0600, 1, 64)
#endif
            })
        }
    }
}
