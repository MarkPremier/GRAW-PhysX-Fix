# Ghost Recon Advanced Warfighter -- let graw.exe use 4 GB of memory (the "4 GB patch")
#
# graw.exe is a 32-bit program limited to 2 GB of address space. With the PhysX fix,
# NVIDIA's PhysX 2.3.3 and 2.8.3 engines and the CUDA runtime all load into that
# space next to the game, so large maps with many explosions can run short. This
# sets one bit in graw.exe's header (IMAGE_FILE_LARGE_ADDRESS_AWARE) so 64-bit
# Windows gives it 4 GB. A backup is kept as graw.exe.bak -- copy it back over
# graw.exe to undo.
#
# Put this file (and Enable-4GB.cmd) in the game folder, next to graw.exe, and
# double-click Enable-4GB.cmd.
param([switch]$Elevated)
$ErrorActionPreference = 'Stop'
function Finish($msg, $code) { Write-Host ""; Write-Host $msg; Write-Host ""; Read-Host "Press Enter to close" | Out-Null; exit $code }

$dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$exe = Join-Path $dir 'graw.exe'
if (-not (Test-Path -LiteralPath $exe)) { Finish "graw.exe was not found in $dir. Put this script in the GRAW folder (next to graw.exe)." 1 }
if (Get-Process -Name graw -ErrorAction SilentlyContinue) { Finish "GRAW is running -- close the game first, then run this again." 1 }

$b = [IO.File]::ReadAllBytes($exe)
$pe = [BitConverter]::ToInt32($b, 0x3C)
if ($pe -lt 0x40 -or $pe -gt $b.Length - 64 -or [BitConverter]::ToUInt32($b, $pe) -ne 0x00004550 -or [BitConverter]::ToUInt16($b, $pe + 4) -ne 0x014C) {
    Finish "graw.exe doesn't look like the expected 32-bit program -- nothing was changed." 1
}
$off = $pe + 22
$ch = [BitConverter]::ToUInt16($b, $off)
if ($ch -band 0x20) { Finish "graw.exe can already use 4 GB -- nothing to do." 0 }

# Writing into Program Files may need administrator rights: ask once.
try { $fs = [IO.File]::Open($exe, 'Open', 'ReadWrite', 'None'); $fs.Close() }
catch {
    if ($Elevated) { Finish "Couldn't write to graw.exe even as administrator: $($_.Exception.Message)" 1 }
    Start-Process powershell.exe -Verb RunAs -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$($MyInvocation.MyCommand.Path)`"", '-Elevated')
    exit 0
}

$bak = "$exe.bak"
if (-not (Test-Path -LiteralPath $bak)) { Copy-Item -LiteralPath $exe -Destination $bak; Write-Host "Backup saved: $bak" }
$ch = $ch -bor 0x20
$b[$off] = [byte]($ch -band 0xFF); $b[$off + 1] = [byte]($ch -shr 8)
[IO.File]::WriteAllBytes($exe, $b)
$check = [BitConverter]::ToUInt16([IO.File]::ReadAllBytes($exe), $off)
if ($check -band 0x20) { Finish "Done: graw.exe can now use 4 GB. To undo, copy graw.exe.bak over graw.exe." 0 }
Finish "Something went wrong -- the flag didn't stick. Your backup is at $bak." 1
