#Requires -Version 7.0
param(
    [Parameter(Mandatory)][string]$BuildDirectory,
    [string]$Configuration = "$env:USERPROFILE/.config/prappy/development-signing.json"
)
$ErrorActionPreference='Stop'
if (!(Test-Path -LiteralPath $Configuration)) {
    throw "Development signing isn't configured. Expected $Configuration. See docs/development-signing.md."
}
$settings=Get-Content -LiteralPath $Configuration -Raw | ConvertFrom-Json
$thumbprint=([string]$settings.certificate_thumbprint).Replace(' ','').ToUpperInvariant()
if ($thumbprint -notmatch '^[0-9A-F]{40}$') { throw 'Invalid development certificate thumbprint.' }
$certificate=Get-Item -LiteralPath "Cert:/CurrentUser/My/$thumbprint" -ErrorAction Stop
if (!$certificate.HasPrivateKey -or $certificate.NotBefore -gt (Get-Date) -or $certificate.NotAfter -le (Get-Date)) {
    throw 'The configured development signing certificate has no private key or is outside its validity period.'
}
$hasCodeSigning = $false
foreach ($eku in $certificate.EnhancedKeyUsageList) {
    if ($eku.ObjectId -eq '1.3.6.1.5.5.7.3.3') { $hasCodeSigning = $true; break }
}
if (!$hasCodeSigning) {
    throw 'The configured development signing certificate does not have the Code Signing EKU (1.3.6.1.5.5.7.3.3).'
}
if ($certificate.NotAfter -lt (Get-Date).AddDays(14)) {
    Write-Warning "Development certificate expires $($certificate.NotAfter). Renew and explicitly trust its replacement before expiry."
}
function Test-AcceptedSignature($signature, [string]$expectedThumbprint) {
    if (!$signature -or !$signature.SignerCertificate) { return $false }
    if ($signature.Status -eq 'Valid') { return $true }
    # Self-signed dev cert trusted via App Control (not Trusted Root) returns UnknownError with this exact chain message.
    # HashMismatch, NotSigned, NotTrusted, Revoked, or other UnknownError statuses fail closed.
    if ($signature.Status -eq 'UnknownError' -and
        $signature.SignerCertificate.Thumbprint -eq $expectedThumbprint -and
        $signature.StatusMessage -like '*terminated in a root certificate which is not trusted by the trust provider*') {
        return $true
    }
    return $false
}
$sdk=Get-ChildItem "${env:ProgramFiles(x86)}/Windows Kits/10/bin/*/x64/signtool.exe" |
    Sort-Object { [version]$_.Directory.Parent.Name } -Descending | Select-Object -First 1
if (!$sdk) { throw 'Windows SDK x64 SignTool is missing.' }
$root=(Resolve-Path -LiteralPath $BuildDirectory).Path
$files=@(Get-ChildItem -LiteralPath $root,(Join-Path $root 'tests') -File | Where-Object { $_.Extension -in '.exe','.dll' })
if (!$files.Count) { throw "No executable artifacts in $root" }
foreach ($file in $files) {
    $signature=Get-AuthenticodeSignature -LiteralPath $file.FullName
    # Retain valid Microsoft/vendor signatures, and signatures on unchanged local builds.
    if (Test-AcceptedSignature $signature $thumbprint) { continue }
    if ($signature.Status -ne 'NotSigned') {
        throw "Refusing to replace an invalid existing signature on $($file.FullName): $($signature.Status) ($($signature.StatusMessage))"
    }
    & $sdk.FullName sign /fd SHA256 /s My /sha1 $thumbprint $file.FullName
    if ($LASTEXITCODE -ne 0) { throw "Development signing failed: $($file.FullName)" }
    $verified=Get-AuthenticodeSignature -LiteralPath $file.FullName
    if (!(Test-AcceptedSignature $verified $thumbprint) -or $verified.SignerCertificate.Thumbprint -ne $thumbprint) {
        throw "Development signature validation failed on $($file.FullName): $($verified.Status) ($($verified.StatusMessage))"
    }
}
$artifacts=@($files | ForEach-Object {
    $signature=Get-AuthenticodeSignature -LiteralPath $_.FullName
    if (!(Test-AcceptedSignature $signature $thumbprint)) {
        throw "Invalid final signature on $($_.FullName): $($signature.Status) ($($signature.StatusMessage))"
    }
    [ordered]@{file=[IO.Path]::GetRelativePath($root,$_.FullName);sha256=(Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash;
        signer=$signature.SignerCertificate.Subject;thumbprint=$signature.SignerCertificate.Thumbprint}
})
[ordered]@{signed_at=(Get-Date).ToUniversalTime().ToString('o');artifacts=$artifacts} |
    ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $root 'development-signatures.json') -Encoding utf8
Write-Host 'PASS verified local development signatures; Windows security policy unchanged.'
