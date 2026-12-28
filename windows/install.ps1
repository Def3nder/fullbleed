# Install FullBleed for the current user. No administrator rights needed.
# Run it again from a newer download to upgrade.
#   -NoPath leaves PATH alone, -NoShortcut skips the Start menu entry.
param([string]$Target = "$env:LOCALAPPDATA\Programs\FullBleed", [switch]$NoPath, [switch]$NoShortcut)
$ErrorActionPreference = 'Stop'
$files = 'FullBleed.exe', 'fullbleed.com', 'uninstall.ps1', 'LICENSE-Blood.txt', 'LICENSE-Material.txt', 'ThirdParty.txt'
$app = Join-Path $Target 'FullBleed.exe'

if (Get-Process FullBleed -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $app }) {
    throw 'Save your documents and close FullBleed, then run this again.'
}
New-Item -ItemType Directory -Force $Target | Out-Null
foreach ($file in $files) {
    $source = Join-Path $PSScriptRoot $file
    if (Test-Path -LiteralPath $source) {
        Copy-Item -LiteralPath $source -Destination $Target -Force
        Unblock-File -LiteralPath (Join-Path $Target $file)
    }
}

$classes = 'HKCU:\Software\Classes'
$command = "`"$app`" `"%1`""
function Set-Key($key, $name, $value) {
    if (-not (Test-Path -LiteralPath $key)) { New-Item -Path $key -Force | Out-Null }
    New-ItemProperty -LiteralPath $key -Name $name -Value $value -PropertyType String -Force | Out-Null
}
# The same entries as Settings > General > Make Default. This offers FullBleed
# under "Open with" and never changes the current default app.
Set-Key "$classes\FullBleed.Markdown" '(default)' 'Markdown document'
Set-Key "$classes\FullBleed.Markdown\DefaultIcon" '(default)' "`"$app`",0"
Set-Key "$classes\FullBleed.Markdown\shell\open\command" '(default)' $command
Set-Key "$classes\fullbleed" '(default)' 'URL:FullBleed theme'
Set-Key "$classes\fullbleed" 'URL Protocol' ''
Set-Key "$classes\fullbleed\shell\open\command" '(default)' $command
$capabilities = 'HKCU:\Software\FullBleed\Capabilities'
Set-Key $capabilities 'ApplicationName' 'FullBleed'
Set-Key $capabilities 'ApplicationDescription' 'Markdown editor and viewer'
foreach ($type in '.md', '.markdown', '.mdown', '.mkd') {
    Set-Key "$classes\$type\OpenWithProgids" 'FullBleed.Markdown' ''
    Set-Key "$capabilities\FileAssociations" $type 'FullBleed.Markdown'
}
Set-Key 'HKCU:\Software\RegisteredApplications' 'FullBleed' 'Software\FullBleed\Capabilities'

if (-not $NoShortcut) {
    $link = (New-Object -ComObject WScript.Shell).CreateShortcut("$([Environment]::GetFolderPath('Programs'))\FullBleed.lnk")
    $link.TargetPath = $app
    $link.Description = 'Markdown editor and viewer'
    $link.Save()
}
if (-not $NoPath) {
    # Keep unexpanded entries such as %USERPROFILE%\bin as they are.
    $key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Environment')
    $path = [string]$key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
    if (($path -split ';') -notcontains $Target) {
        $key.SetValue('Path', (($path.TrimEnd(';'), $Target | Where-Object { $_ }) -join ';'), 'ExpandString')
        # Any change through .NET tells running programs to reload PATH.
        [Environment]::SetEnvironmentVariable('FULLBLEED_INSTALL', $null, 'User')
    }
    $key.Close()
}
Write-Host "Installed FullBleed in $Target. Open a new terminal to use the fullbleed command."
