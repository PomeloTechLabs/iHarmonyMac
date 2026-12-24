param(
    [string]$Studio = 'C:\Program Files\Huawei\DevEco Studio',
    [string]$UpgradeFrom
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath "$PSScriptRoot/..").Path
$env:JAVA_HOME = "$Studio/jbr"
$env:DEVECO_SDK_HOME = "$Studio/sdk"
$hvigor = "$Studio/tools/hvigor/bin/hvigorw.bat"
$ohpm = "$Studio/tools/ohpm/bin/ohpm.bat"
foreach ($drive in @($env:SystemDrive, [IO.Path]::GetPathRoot($root)) | Sort-Object -Unique) {
    if ([IO.DriveInfo]::new($drive).AvailableFreeSpace -lt 30GB) {
        throw "Less than 30 GiB available on $drive"
    }
}
$profile = Get-Content -LiteralPath "$root/harmony/build-profile.json5" -Raw | ConvertFrom-Json
if ($profile.app.signingConfigs.Count -or $profile.app.products.signingConfig) {
    throw 'Use the unsigned build profile for this task.'
}
foreach ($path in @('build/gpu-ohos/libreims_vgpu.so', 'harmony/entry/libs/arm64-v8a/libmine_restore.so',
                    'harmony/entry/src/main/resources/resfile/mine-tlv/minetlv_call.dylib')) {
    if (!(Test-Path -LiteralPath "$root/$path" -PathType Leaf)) {
        throw "Missing $path. Run tools/build-runtime.sh before building the APP."
    }
}
$verify = @('-B', "$root/tools/macos/verify_preview.py", "$root/harmony/build/outputs/default/harmony-default-unsigned.app")
if ($UpgradeFrom) { $verify += @('--upgrade-from', (Resolve-Path -LiteralPath $UpgradeFrom).Path) }
Push-Location "$root/harmony"
try {
    & $ohpm install --all
    if ($LASTEXITCODE) { throw 'ohpm install failed' }
    & $hvigor --mode project -p product=default -p buildMode=release assembleApp
    if ($LASTEXITCODE) { throw 'assembleApp failed' }
    & python @verify
    if ($LASTEXITCODE) { throw 'APP verification failed' }
} finally {
    Pop-Location
}
