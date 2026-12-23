# Makes the lyrics overlay start when you log in to Windows, by putting a
# shortcut to it in your Startup folder. Run with -Remove to undo.
param([switch]$Remove)

$exe = Join-Path $PSScriptRoot 'build\lyrics_overlay.exe'
$link = Join-Path ([Environment]::GetFolderPath('Startup')) 'Lyrics Overlay.lnk'

if ($Remove) {
    if (Test-Path $link) { Remove-Item $link; "Removed $link" } else { "Nothing to remove." }
    return
}
if (-not (Test-Path $exe)) { throw "Not found: $exe (run build.cmd first)" }

$shortcut = (New-Object -ComObject WScript.Shell).CreateShortcut($link)
$shortcut.TargetPath = $exe
$shortcut.WorkingDirectory = Split-Path $exe
$shortcut.Description = 'Lyrics overlay for Spotify'
$shortcut.Save()
"Created $link"
"Starts  $exe"
