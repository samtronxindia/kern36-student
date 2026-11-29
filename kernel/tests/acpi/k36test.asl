/*
 * k36test.asl - a test SSDT for kern36's ACPI code, loaded into QEMU with
 *     -acpitable file=$(O)/k36test.aml       (built with the host iasl, see run_acpi_tests.py)
 *
 * QEMU's machines have no battery, AC adapter, lid, thermal zone or embedded controller.
 * This table adds fake ones defined entirely in AML, so that the kernel's battery/AC/thermal
 * code, the notify path (Notify -> ACPICA -> AcpiOsExecute -> acpid -> handler), AML
 * mutexes (AcpiOsWaitSemaphore), AML Sleep (AcpiOsSleep) and the EC "absent" path all run:
 *
 *  - \_SB.ADP1 (ACPI0003)  AC adapter, _PSR = ACON
 *  - \_SB.BAT0 (PNP0C0A)   battery: _BIF/_BIX fixed packages; _BST simulates charging when
 *                          ACON = 1 and discharging when 0. Every 4th _BST call toggles ACON
 *                          and Notify()s ADP1 and BAT0 with 0x80 (status changed), so simply
 *                          reading the battery state from user space (acpi -V) makes the
 *                          firmware send notifications that acpid must handle.
 *  - \_SB.LID0 (PNP0C0D)   lid, _LID = 1 (open)
 *  - \_SB.PWRB (PNP0C0C)   a control-method power button (as well as QEMU's fixed one)
 *  - \_SB.EC0  (PNP0C09)   an EC at ports 0x62/0x66, where QEMU has nothing (reads 0xFF):
 *                          the driver must see that it does not respond and NOT install its
 *                          handler, so _REG is never called and ECOK stays 0.
 *                          With acpitest=ec|ecpower the kernel serves those ports from its
 *                          simulated EC (kernel/acpi/ec_sim.c): then _REG sets ECOK, _TMP and
 *                          _PSV read EC bytes 0x30/0x31, and the query methods run:
 *                            _Q20  (pending at boot) AC adapter toggled, writes EC byte 0x31
 *                            _Q21  battery information changed + lid notification
 *                            _Q22  Notify(PWRB, 0x80): the power button, through the EC
 *  - \_TZ.TZ0              thermal zone: _TMP = EC byte 0x30 if ECOK, else 37.0 C;
 *                          _PSV = EC byte 0x31 if ECOK, else 85.0 C
 *  - \_SB.K36T             test status: KTIK counts _BST calls, KNOT counts notifications
 */
DefinitionBlock ("", "SSDT", 2, "KERN36", "K36TEST", 0x00000001)
{
    Scope (\_SB)
    {
        Name (ACON, One)            /* AC adapter on-line */
        Name (CAPR, 4000)           /* remaining capacity, mWh */
        Name (KTIK, Zero)           /* number of _BST evaluations */
        Name (KNOT, Zero)           /* number of Notify() sent */
        Mutex (BMTX, 0)

        Device (ADP1)
        {
            Name (_HID, "ACPI0003")
            Name (_PCL, Package (One) { \_SB })
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
            Method (_PSR, 0, NotSerialized) { Return (ACON) }
        }

        Device (BAT0)
        {
            Name (_HID, EisaId ("PNP0C0A"))
            Name (_UID, One)
            Name (_PCL, Package (One) { \_SB })
            Method (_STA, 0, NotSerialized) { Return (0x1F) }

            Method (_BIF, 0, NotSerialized)
            {
                Return (Package (13) {
                    Zero,           /* power unit: mW / mWh */
                    5200,           /* design capacity */
                    5000,           /* last full charge capacity */
                    One,            /* rechargeable */
                    12000,          /* design voltage, mV */
                    500, 200,       /* warning, low capacity */
                    10, 10,         /* granularity 1, 2 */
                    "K36 Battery",  /* model */
                    "0001",         /* serial */
                    "LION",         /* type */
                    "kern36"        /* OEM */
                })
            }

            /* _BIX revision 1 (ACPI 6.x). Returned through a Name: iasl 20230628 rejects a
             * valid _BIX package literal (its compile-time package check is stricter than
             * ACPICA's runtime check in nsprepkg.c, which accepts this layout). */
            Name (BIXP, Package (21) {
                One,            /* revision 1 */
                Zero,           /* power unit: mW / mWh */
                5200, 5000,     /* design, last full capacity */
                One,            /* rechargeable */
                12000,          /* design voltage */
                500, 200,       /* warning, low */
                7,              /* cycle count */
                95000,          /* measurement accuracy */
                0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF,
                10, 10,         /* granularity */
                "K36 Battery", "0001", "LION", "kern36",
                Zero            /* battery swapping capability: non-swappable */
            })
            Method (_BIX, 0, NotSerialized) { Return (BIXP) }

            Name (BSTP, Package (4) { Zero, 1500, Zero, 12000 })
            Method (_BST, 0, Serialized)
            {
                Acquire (BMTX, 0xFFFF)
                Sleep (1)
                KTIK++
                If (ACON)
                {
                    CAPR += 100
                    If (CAPR > 5000) { CAPR = 5000 }
                    Local1 = 0x02           /* charging */
                }
                Else
                {
                    If (CAPR > 300) { CAPR -= 100 }
                    Local1 = One            /* discharging */
                }
                If ((KTIK % 4) == Zero)
                {
                    ACON ^= One
                    KNOT += 2
                    Notify (\_SB.ADP1, 0x80)
                    Notify (\_SB.BAT0, 0x80)
                }
                BSTP [Zero] = Local1        /* state */
                BSTP [0x02] = CAPR          /* remaining capacity */
                Release (BMTX)
                Return (BSTP)
            }
        }

        Device (LID0)
        {
            Name (_HID, EisaId ("PNP0C0D"))
            Method (_LID, 0, NotSerialized) { Return (One) }
        }

        Device (PWRB)
        {
            Name (_HID, EisaId ("PNP0C0C"))
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }

        Device (EC0)
        {
            Name (_HID, EisaId ("PNP0C09"))
            Name (_UID, One)
            Name (_CRS, ResourceTemplate ()
            {
                IO (Decode16, 0x0062, 0x0062, 0x00, 0x01)
                IO (Decode16, 0x0066, 0x0066, 0x00, 0x01)
            })
            Name (_GPE, 0x07)
            Name (ECOK, Zero)
            OperationRegion (ECOR, EmbeddedControl, Zero, 0xFF)
            Field (ECOR, ByteAcc, Lock, Preserve)
            {
                Offset (0x30),
                ETMP, 8,            /* temperature, degrees C */
                EPSV, 8             /* passive trip point, written by _Q20 */
            }
            Method (_REG, 2, NotSerialized)
            {
                If (Arg0 == 0x03) { ECOK = Arg1 }
            }
            Method (_Q20, 0, NotSerialized)     /* AC adapter changed */
            {
                \_SB.ACON ^= One
                EPSV = 85
                Notify (\_SB.ADP1, 0x80)
            }
            Method (_Q21, 0, NotSerialized)     /* battery information changed, lid */
            {
                Notify (\_SB.BAT0, 0x81)
                Notify (\_SB.LID0, 0x80)
            }
            Method (_Q22, 0, NotSerialized)     /* power button (EC-reported) */
            {
                Notify (\_SB.PWRB, 0x80)
            }
        }

        Device (K36T)
        {
            Name (_HID, "KERN0036")
            Method (_STA, 0, NotSerialized) { Return (0x0F) }
        }
    }

    Scope (\_TZ)
    {
        ThermalZone (TZ0)
        {
            Method (_TMP, 0, Serialized)
            {
                If (\_SB.EC0.ECOK) { Return (2732 + (\_SB.EC0.ETMP * 10)) }
                Return (3102)       /* 37.0 C */
            }
            Method (_CRT, 0, NotSerialized) { Return (3732) }   /* 100.0 C */
            Method (_PSV, 0, Serialized)
            {
                If (\_SB.EC0.ECOK) { Return (2732 + (\_SB.EC0.EPSV * 10)) }
                Return (3582)       /* 85.0 C */
            }
        }
    }
}
