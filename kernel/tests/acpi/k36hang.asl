/*
 * k36hang.asl - a misbehaving SSDT for the `hang` scenario of run_acpi_tests.py: the _INI of
 * \_SB.HANG never returns by itself (an endless While loop that sleeps). kern36 must not hang
 * silently: the bring-up watchdog names the phase and the AML method every 5 s, ACPICA ends
 * the loop after its 30 s limit (AE_AML_LOOP_TIMEOUT), the failed _INI is logged, and the
 * boot continues to a login prompt with the rest of ACPI working.
 */
DefinitionBlock ("", "SSDT", 2, "KERN36", "K36HANG", 0x00000001)
{
    Scope (\_SB)
    {
        Device (HANG)
        {
            Name (_HID, "KERN0037")
            Name (CNT, Zero)
            Method (_INI, 0, NotSerialized)
            {
                While (One)
                {
                    CNT++
                    Sleep (20)
                }
            }
        }
    }
}
