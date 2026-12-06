# Signs the fixed APK with the key that signed the app already on the phone, then updates the app
# in place (game data and saves stay). Refuses to sign if the keystore is not that key, because an
# APK signed with any other key cannot replace the installed app.
#
#   .\Sign-And-Install.ps1                 sign and install
#   .\Sign-And-Install.ps1 -NoInstall      sign only
#
# Keys and APKs are deliberately kept outside the repository, in the folder that contains the
# checkout (the "workspace"): <workspace>\keys\debug.keystore and <workspace>\out\*.apk.
param(
    [string]$Workspace = (Split-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) -Parent),
    [string]$Keystore = '',
    [string]$Unsigned = '',
    [string]$Signed = '',
    [string]$Serial = '',
    [string]$StorePass = 'android',
    [string]$Alias = 'androiddebugkey',
    # SHA-256 of the certificate of the app on the phone (org.fnvprobe, key created 2026-12-01 19:57 UTC).
    [string]$ExpectedCert = '1f40e043c8e2fad871b447ae21bbb604599a546cf5900fe342bc948c6796707b',
    [switch]$NoInstall
)
$ErrorActionPreference = 'Stop'
if (!$Keystore) { $Keystore = Join-Path $Workspace 'keys\debug.keystore' }
if (!$Unsigned) { $Unsigned = Join-Path $Workspace 'out\NewVegas-heapfix-unsigned.apk' }
if (!$Signed) { $Signed = Join-Path $Workspace 'out\NewVegas-heapfix.apk' }
$expected = $ExpectedCert.ToLowerInvariant()

$builder = Join-Path $env:LOCALAPPDATA 'NewVegasBuilder'
$jdkBin = Join-Path $builder 'jdk-21.0.13.0.2\jdk-21.0.13.0.2+1\bin'
$java = Join-Path $jdkBin 'java.exe'
$keytool = Join-Path $jdkBin 'keytool.exe'
$apksigner = Join-Path $builder 'android-sdk\build-tools\34.0.0\lib\apksigner.jar'
foreach ($path in @($java, $keytool, $apksigner, $Unsigned)) {
    if (!(Test-Path -LiteralPath $path)) { throw "Missing: $path" }
}
if (!(Test-Path -LiteralPath $Keystore)) {
    throw "No keystore at $Keystore. Copy debug.keystore from the computer that built the phone's app to that path."
}

$listing = & $keytool -list -v -keystore $Keystore -storepass $StorePass -alias $Alias
if ($LASTEXITCODE -ne 0) { throw "keytool could not read $Keystore (wrong password or alias?)." }
$line = $listing | Where-Object { $_ -match 'SHA-?256:\s*([0-9A-Fa-f:]+)' } | Select-Object -First 1
if (!$line) { throw 'Could not find a SHA-256 fingerprint in the keytool output.' }
$null = $line -match 'SHA-?256:\s*([0-9A-Fa-f:]+)'
$actual = ($Matches[1] -replace ':', '').ToLowerInvariant()
if ($actual -ne $expected) {
    throw "This is not the key that signed the app on the phone.`n  keystore: $actual`n  phone:    $expected"
}
Write-Host 'Keystore matches the app on the phone.'

Copy-Item -LiteralPath $Unsigned -Destination $Signed -Force
& $java -jar $apksigner sign --ks $Keystore --ks-pass "pass:$StorePass" --ks-key-alias $Alias --key-pass "pass:$StorePass" $Signed
if ($LASTEXITCODE -ne 0) { throw 'apksigner sign failed.' }
$check = & $java -jar $apksigner verify --print-certs $Signed
if ($LASTEXITCODE -ne 0 -or !($check -match $expected)) { throw 'The signed APK did not verify with the expected certificate.' }
Remove-Item -LiteralPath "$Signed.idsig" -ErrorAction SilentlyContinue
Write-Host "Signed: $Signed"

if ($NoInstall) { return }
$adb = (Get-Command adb -ErrorAction Stop).Source
if ($Serial) { & $adb -s $Serial install -r $Signed } else { & $adb install -r $Signed }
if ($LASTEXITCODE -ne 0) { throw 'adb install failed. Nothing was removed from the phone.' }
Write-Host 'Installed. Game data and saves were kept.'
