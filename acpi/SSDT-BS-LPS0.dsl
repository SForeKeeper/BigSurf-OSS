// The attended BigSurf Deep Idle kit injects this table in its own config.
DefinitionBlock ("", "SSDT", 2, "BIGSRF", "BSLPS0", 1)
{
    Scope (\_SB)
    {
        Name (LPS0, One)
    }
}
