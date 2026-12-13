# Builds the standalone SGHdesk pipeline probe with the MSVC toolchain.
# ASCII only: PowerShell 5 parses .ps1 files as the system ANSI code page.
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$vcvars = 'C:\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
if (-not (Test-Path $vcvars)) {
  $found = Get-ChildItem 'C:\Program Files\Microsoft Visual Studio','C:\Program Files (x86)\Microsoft Visual Studio' -Filter vcvars64.bat -Recurse -ErrorAction SilentlyContinue | Select-Object -First 1
  if (-not $found) { throw 'vcvars64.bat not found, install the MSVC build tools first' }
  $vcvars = $found.FullName
}

# The build tools installer does not always register the Windows SDK before the
# first vcvars call, so the SDK paths are passed to the compiler explicitly.
$sdkRoot = 'C:\Program Files (x86)\Windows Kits\10'
$sdkVer = Get-ChildItem "$sdkRoot\Include" -Directory -ErrorAction SilentlyContinue |
          Sort-Object Name -Descending | Select-Object -First 1
if (-not $sdkVer) { throw 'Windows SDK not found' }
$v = $sdkVer.Name

$sdkFlags = ''
foreach ($d in 'ucrt','shared','um','winrt','cppwinrt') {
  $p = "$sdkRoot\Include\$v\$d"
  if (Test-Path $p) { $sdkFlags += " /I`"$p`"" }
}
foreach ($d in 'ucrt','um') {
  $p = "$sdkRoot\Lib\$v\$d\x64"
  if (Test-Path $p) { $sdkFlags += " /LIBPATH:`"$p`"" }
}

$src = Join-Path $root 'main.cpp'
$cap = Join-Path $root '..\..\submodules\minirtc\src\sgh\sgh_gpu_capture.cpp'
$enc = Join-Path $root '..\..\submodules\minirtc\src\sgh\sgh_wmf_h264_encoder.cpp'
$out = Join-Path $root 'sgh_probe.exe'

$cl = "call `"$vcvars`" >nul && cl /nologo /std:c++17 /EHsc /O2 /MT /W3 /DUNICODE /D_UNICODE$sdkFlags `"$src`" `"$cap`" `"$enc`" /Fe:`"$out`" /link windowsapp.lib d3d11.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib"

Push-Location $root
try {
  cmd /c $cl
  if ($LASTEXITCODE -ne 0) { throw "compile failed with exit code $LASTEXITCODE" }
  Write-Host "built $out"
} finally {
  Pop-Location
}
