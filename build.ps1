# Bakes the glyphs from your own Windows fonts, compiles resource-widget.exe into this folder and runs the tests.
# Needs Python with Pillow, the Visual C++ build tools and a Windows SDK.
param([string]$Python = 'python')
$ErrorActionPreference = 'Stop'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw 'Visual C++ build tools not found' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'Visual C++ build tools not found' }
& $Python -B "$PSScriptRoot\src\gen.py"
if ($LASTEXITCODE) { throw 'Baking the glyphs failed (is Pillow installed?)' }
$out = Join-Path $env:TEMP 'resource-widget-build'
New-Item -ItemType Directory -Force $out | Out-Null
$libs = 'user32.lib gdi32.lib kernel32.lib advapi32.lib iphlpapi.lib imm32.lib ntdll.lib'
$cl = 'cl /nologo /W3 /O1 /Oi /GS- /utf-8 /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0A00'
$cmd = @"
@call "$vs\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
@cd /d "$PSScriptRoot\src"
$cl /LD /DTEST /Fo"$out\test.obj" /Fe"$out\resource-widget-test.dll" resource-widget.c /link /NOIMPLIB /NOEXP $libs || exit /b 1
$cl /Gs999999 /Fo"$out\widget.obj" /Fe"$out\resource-widget.exe" resource-widget.c /link /NODEFAULTLIB /ENTRY:start /SUBSYSTEM:WINDOWS /OPT:REF,ICF $libs || exit /b 1
"@
Set-Content -Encoding ascii "$out\build.cmd" $cmd
cmd /c "$out\build.cmd"
if ($LASTEXITCODE) { throw 'Compile failed' }
& $Python -B "$PSScriptRoot\tests\test_widget.py"
if ($LASTEXITCODE) { throw 'Tests failed; resource-widget.exe not replaced' }
# A running exe cannot be overwritten, but it can be moved aside.
$exe = Join-Path $PSScriptRoot 'resource-widget.exe'
if (Test-Path $exe) { Move-Item -Force $exe "$out\resource-widget-old-$PID.exe" }
Copy-Item "$out\resource-widget.exe" $exe
Get-Item $exe | Select-Object FullName, Length
