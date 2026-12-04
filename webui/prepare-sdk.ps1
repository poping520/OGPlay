$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$sdkRoot = Join-Path $repoRoot '.local/gui-v2'
New-Item -ItemType Directory -Force $sdkRoot | Out-Null
$archive = Join-Path $sdkRoot 'webview2.zip'
Invoke-WebRequest 'https://api.nuget.org/v3-flatcontainer/microsoft.web.webview2/1.0.1661.34/microsoft.web.webview2.1.0.1661.34.nupkg' -OutFile $archive -TimeoutSec 120
if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne 'BAD4C011C20AB68526C4C1448DA05A6297586806123019AC89387FC62F46C3CE') {
    throw 'WebView2 SDK SHA-256 mismatch'
}
Expand-Archive -LiteralPath $archive -DestinationPath (Join-Path $sdkRoot 'webview2') -Force
