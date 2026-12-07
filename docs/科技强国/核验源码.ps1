#requires -Version 7.0
$ErrorActionPreference = 'Stop'
Push-Location (Join-Path $PSScriptRoot Cabbird)
try {
    $revision = '16cf426a8e5f62a11553d453fcfe13389d51b0b9'
    if ((git rev-parse HEAD) -ne $revision) { throw '请核对父仓库固定的 Cabbird 提交' }
    if ((git rev-parse --is-shallow-repository) -ne 'false') { throw '浅克隆无法核验历史' }
    git fsck --full
    if ($LASTEXITCODE -ne 0 -or (git status --porcelain)) { throw '对象或工作树检查失败' }
    $files = @(git ls-files)
    if ($files.Count -ne 700) { throw '跟踪文件数量变化' }
    $json = @($files -like '*.json')
    foreach ($path in $json) {
        $null = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json -AsHashtable
    }
    $manifests = @($files -match '^plugins/[^/]+/manifest.json$')
    $inventory = foreach ($path in $manifests) {
        $m = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json
        $dir = (Split-Path $path).Replace('\','/')
        $profiles = @($files -like "$dir/profile/*.profile.json")
        $dll = ".build/windows-vs2026/package/$(Split-Path $dir -Leaf)/plugin.dll"
        [pscustomobject]@{
            Plugin = Split-Path $dir -Leaf
            Id = $m.id
            Version = $m.version
            Phase = $m.loadPhase
            ProfileFiles = $profiles.Count
            Services = $m.services.id -join ', '
            LocalDll = Test-Path -LiteralPath $dll
        }
    }
    if ($inventory.Count -ne 37 -or ($inventory.Id | Sort-Object -Unique).Count -ne 37) { throw '插件清单异常' }
    foreach ($check in 'profiles','i18n') {
        pwsh -NoProfile -File "tools/check_plugin_$check.ps1" | Out-Host
        if ($LASTEXITCODE) { throw "$check 检查失败" }
    }
    Write-Host "$($files.Count) files, $($json.Count) JSON, $($inventory.Count) plugins"
    $inventory
} finally { Pop-Location }
