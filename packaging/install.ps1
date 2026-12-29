<#
.SYNOPSIS
Installs the 4D ODBC driver from this folder, or removes it with -Remove.

.DESCRIPTION
Run it as administrator:
  powershell -ExecutionPolicy Bypass -File install.ps1
The driver is registered through SQLInstallDriverExW, the function that ODBC has for it.
Data sources that use the driver are kept when it is removed.
#>
param([switch]$Remove, [string]$Directory = "$env:ProgramFiles\fourd-odbc")
$ErrorActionPreference = 'Stop'
$name = '4D (fourd-odbc)'
if (-not [Environment]::Is64BitProcess) { throw 'Please use the 64-bit PowerShell.' }

Add-Type -Namespace FourD -Name Odbc -MemberDefinition @'
[DllImport("odbccp32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
public static extern bool SQLInstallDriverExW(string driver, string pathIn, System.Text.StringBuilder pathOut,
    ushort size, out ushort length, ushort request, out uint usage);
[DllImport("odbccp32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
public static extern bool SQLRemoveDriverW(string driver, bool removeSources, out uint usage);
[DllImport("odbccp32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
public static extern short SQLInstallerErrorW(ushort number, out uint code, System.Text.StringBuilder text,
    ushort size, out ushort length);
'@
function Fail($what) {
  $text = New-Object Text.StringBuilder 512
  $code = [uint32]0; $length = [uint16]0
  [void][FourD.Odbc]::SQLInstallerErrorW(1, [ref]$code, $text, 512, [ref]$length)
  throw "$what failed: $text ($code)"
}

$usage = [uint32]0
# Each installation counts as a user of the driver; there is to be one at most.
while ((Test-Path "HKLM:\SOFTWARE\ODBC\ODBCINST.INI\$name")) {
  if (-not [FourD.Odbc]::SQLRemoveDriverW($name, $false, [ref]$usage)) { Fail 'SQLRemoveDriver' }
  if ($usage -eq 0) { break }
}
if ($Remove) {
  if (Test-Path "$Directory\fourdodbc.dll") { Remove-Item -Recurse $Directory }
  "$name is removed"
  return
}
New-Item -ItemType Directory -Force $Directory | Out-Null
foreach ($file in 'fourdodbc.dll', 'install.ps1', 'LICENSE', 'THIRD_PARTY_NOTICES.md') {
  Copy-Item -Force (Join-Path $PSScriptRoot $file) $Directory
}
$z = [char]0
$driver = "$name${z}Driver=fourdodbc.dll${z}Setup=fourdodbc.dll${z}APILevel=1${z}ConnectFunctions=YYN${z}" +
  "DriverODBCVer=03.80${z}FileUsage=0${z}SQLLevel=0${z}${z}"
$out = New-Object Text.StringBuilder 512
$length = [uint16]0
if (-not [FourD.Odbc]::SQLInstallDriverExW($driver, $Directory, $out, 512, [ref]$length, 2, [ref]$usage)) { Fail 'SQLInstallDriverEx' }
"$name is installed in $out"
