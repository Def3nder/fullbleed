# Remove FullBleed for the current user. Settings and themes stay in
# %APPDATA%\FullBleed. Delete that folder yourself to remove them too.
param([string]$Target = $PSScriptRoot)
$ErrorActionPreference = 'Stop'
$app = Join-Path $Target 'FullBleed.exe'
if (-not (Test-Path -LiteralPath $app)) { throw "FullBleed is not installed in $Target." }
if (Get-Process FullBleed -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $app }) {
    throw 'Save your documents and close FullBleed, then run this again.'
}

# Leave registry entries alone if they belong to another copy.
$classes = 'HKCU:\Software\Classes'
$command = "$classes\FullBleed.Markdown\shell\open\command"
$owner = if (Test-Path -LiteralPath $command) { (Get-Item -LiteralPath $command).GetValue('') } else { '' }
if ($owner -like "*$app*") {
    foreach ($key in "$classes\FullBleed.Markdown", "$classes\fullbleed", 'HKCU:\Software\FullBleed\Capabilities') {
        if (Test-Path -LiteralPath $key) { Remove-Item -LiteralPath $key -Recurse }
    }
    foreach ($type in '.md', '.markdown', '.mdown', '.mkd') {
        Remove-ItemProperty -LiteralPath "$classes\$type\OpenWithProgids" -Name 'FullBleed.Markdown' -ErrorAction SilentlyContinue
    }
    Remove-ItemProperty -LiteralPath 'HKCU:\Software\RegisteredApplications' -Name 'FullBleed' -ErrorAction SilentlyContinue
}
$shortcut = "$([Environment]::GetFolderPath('Programs'))\FullBleed.lnk"
if ((Test-Path -LiteralPath $shortcut) -and (New-Object -ComObject WScript.Shell).CreateShortcut($shortcut).TargetPath -eq $app) {
    Remove-Item -LiteralPath $shortcut
}
$key = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey('Environment')
$path = [string]$key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
if (($path -split ';') -contains $Target) {
    $key.SetValue('Path', (($path -split ';' | Where-Object { $_ -ne $Target }) -join ';'), 'ExpandString')
    [Environment]::SetEnvironmentVariable('FULLBLEED_INSTALL', $null, 'User')
}
$key.Close()

# Only delete the files the installer wrote.
foreach ($file in 'FullBleed.exe', 'fullbleed.com', 'LICENSE-Blood.txt', 'LICENSE-Material.txt', 'ThirdParty.txt', 'uninstall.ps1') {
    $item = Join-Path $Target $file
    if (Test-Path -LiteralPath $item) { Remove-Item -LiteralPath $item }
}
if (-not (Get-ChildItem -LiteralPath $Target -Force)) { Remove-Item -LiteralPath $Target }
Write-Host 'Removed FullBleed. Your settings are still in %APPDATA%\FullBleed.'
