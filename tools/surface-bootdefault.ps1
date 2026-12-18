# OpenCore's default boot entry from Windows on the Surface (run elevated, over ssh).
#   -Read                               hex, sha256 and attributes of OCBt0080 / OCBtOrder (OpenCore,
#                                       RequestBootVarRouting) and the firmware's Boot0080 / BootOrder / BootCurrent
#   -Write <hexfile> -ExpectOldSha <sha> write OCBt0080 with the attributes it has now, only when its current
#                                       sha256 is <sha>; the old value goes to <hexfile>.old-<sha12>.hex first,
#                                       then the variable is read back and compared
# The hex file is what tools/surface-bootdefault.py build prints (one line of hex).
param(
    [switch]$Read,
    [string]$Write,
    [string]$ExpectOldSha
)
$ErrorActionPreference = 'Stop'

$OcGuid = '{4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102}'
$EfiGuid = '{8BE4DF61-93CA-11D2-AA0D-00E098032B8C}'
$ExpectedAttributes = 7  # NON_VOLATILE | BOOTSERVICE_ACCESS | RUNTIME_ACCESS

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class BsFw {
    [StructLayout(LayoutKind.Sequential)] struct LUID { public uint Low; public int High; }
    [StructLayout(LayoutKind.Sequential)] struct TP { public uint Count; public LUID Luid; public uint Attr; }
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool OpenProcessToken(IntPtr p, uint a, out IntPtr t);
    [DllImport("advapi32.dll", SetLastError=true, CharSet=CharSet.Unicode)] static extern bool LookupPrivilegeValue(string s, string n, out LUID l);
    [DllImport("advapi32.dll", SetLastError=true)] static extern bool AdjustTokenPrivileges(IntPtr t, bool d, ref TP n, uint l, IntPtr p, IntPtr r);
    [DllImport("kernel32.dll")] static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    static extern uint GetFirmwareEnvironmentVariableExW(string name, string guid, byte[] buf, uint size, out uint attr);
    [DllImport("kernel32.dll", SetLastError=true, CharSet=CharSet.Unicode)]
    static extern bool SetFirmwareEnvironmentVariableExW(string name, string guid, byte[] buf, uint size, uint attr);
    public static void Enable() {
        IntPtr t; LUID l;
        if (!OpenProcessToken(GetCurrentProcess(), 0x28, out t)) throw new Exception("OpenProcessToken " + Marshal.GetLastWin32Error());
        if (!LookupPrivilegeValue(null, "SeSystemEnvironmentPrivilege", out l)) throw new Exception("LookupPrivilegeValue " + Marshal.GetLastWin32Error());
        TP tp = new TP(); tp.Count = 1; tp.Luid = l; tp.Attr = 2;
        AdjustTokenPrivileges(t, false, ref tp, 0, IntPtr.Zero, IntPtr.Zero);
        int e = Marshal.GetLastWin32Error();
        if (e != 0) throw new Exception("AdjustTokenPrivileges " + e + " (not elevated?)");
    }
    // null when absent (203); throws on any other error
    public static byte[] Get(string name, string guid, out uint attr) {
        byte[] buf = new byte[65536];
        uint n = GetFirmwareEnvironmentVariableExW(name, guid, buf, (uint)buf.Length, out attr);
        if (n == 0) {
            int e = Marshal.GetLastWin32Error();
            if (e == 203) return null;
            throw new Exception("GetFirmwareEnvironmentVariableExW " + name + " error " + e);
        }
        byte[] r = new byte[n]; Array.Copy(buf, r, n); return r;
    }
    public static void Set(string name, string guid, byte[] v, uint attr) {
        if (!SetFirmwareEnvironmentVariableExW(name, guid, v, (uint)v.Length, attr))
            throw new Exception("SetFirmwareEnvironmentVariableExW " + name + " error " + Marshal.GetLastWin32Error());
    }
}
'@

function Hex([byte[]]$b) { ($b | ForEach-Object { $_.ToString('x2') }) -join '' }
function Sha([byte[]]$b) { Hex ([System.Security.Cryptography.SHA256]::Create().ComputeHash($b)) }
function Show([string]$name, [string]$guid) {
    $attr = [uint32]0
    $v = [BsFw]::Get($name, $guid, [ref]$attr)
    if ($null -eq $v) { Write-Output "$guid`:$name absent"; return }
    Write-Output "$guid`:$name attributes=$attr length=$($v.Length) sha256=$(Sha $v)"
    Write-Output "  $(Hex $v)"
}

[BsFw]::Enable()

if ($Read) {
    Show 'OCBt0080' $OcGuid
    Show 'OCBtOrder' $OcGuid
    Show 'Boot0080' $EfiGuid
    Show 'BootOrder' $EfiGuid
    Show 'BootCurrent' $EfiGuid
    exit 0
}

if ($Write) {
    if (-not $ExpectOldSha) { throw '-Write needs -ExpectOldSha <sha256 of the current OCBt0080>' }
    $text = ((Get-Content -Raw -LiteralPath $Write) -replace '\s', '').ToLower()
    if ($text -notmatch '^([0-9a-f]{2})+$') { throw "$Write is not one line of hex" }
    $new = [byte[]]::new($text.Length / 2)
    for ($i = 0; $i -lt $new.Length; $i++) { $new[$i] = [Convert]::ToByte($text.Substring(2 * $i, 2), 16) }
    $attr = [uint32]0
    $old = [BsFw]::Get('OCBt0080', $OcGuid, [ref]$attr)
    if ($null -eq $old) { throw 'OCBt0080 is absent; not writing' }
    $oldSha = Sha $old
    if ($oldSha -ne $ExpectOldSha.ToLower()) { throw "OCBt0080 sha256 is $oldSha, not $ExpectOldSha; not writing" }
    if ($attr -ne $ExpectedAttributes) { throw "OCBt0080 attributes are $attr, not $ExpectedAttributes; not writing" }
    $save = "$Write.old-$($oldSha.Substring(0, 12)).hex"
    Set-Content -LiteralPath $save -Value (Hex $old) -NoNewline
    if ((((Get-Content -Raw -LiteralPath $save) -replace '\s', '')) -ne (Hex $old)) { throw "saving the old value to $save failed; not writing" }
    Write-Output "old value saved to $save (sha256 $oldSha)"
    [BsFw]::Set('OCBt0080', $OcGuid, $new, $attr)
    $back = [BsFw]::Get('OCBt0080', $OcGuid, [ref]$attr)
    if ($null -eq $back -or (Hex $back) -ne (Hex $new)) { throw "read-back of OCBt0080 differs from $Write (restore: -Write $save -ExpectOldSha <sha of the read-back>)" }
    Write-Output "OCBt0080 written, attributes=$attr length=$($new.Length) sha256=$(Sha $new); read-back matches"
    exit 0
}

throw 'usage: -Read | -Write <hexfile> -ExpectOldSha <sha256>'
