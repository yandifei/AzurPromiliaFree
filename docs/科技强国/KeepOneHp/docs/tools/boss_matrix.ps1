# KeepOneHp boss verification matrix.
#
# Reads the Cabbird runtime log and prints one row per guarded boss:
#   cfg, entity, low point reached, seconds spent at the floor, whether any
#   death event fired for that entity, and how the fight ended.
#
# Usage:
#   pwsh -File boss_matrix.ps1                     # today's whole log
#   pwsh -File boss_matrix.ps1 -After "11:30"      # only fights after a time

param(
    [string]$Log = "A:\AzurPromilia\Cabbird-runtime\Cabbird\logs\cabbird-runtime.jsonl",
    [string]$After = ""
)

if (-not (Test-Path $Log)) { Write-Error "log not found: $Log"; exit 1 }

$afterTime = $null
if ($After) { $afterTime = [datetime]::ParseExact($After, "HH:mm", $null) }

function ToLocal([string]$ts) { ([datetime]$ts).ToLocalTime() }

# ---- collect per-entity facts -------------------------------------------------
$targets = @{}   # entity -> @{ cfg; t }
$hp = @{}        # entity -> @{ min; floorTicks; lastBar; lastMax; t; lock }
$dead = @{}      # entity -> count of triggerDead seen for it
$lost = @{}       # entity -> 'dataGone' | 'leftWithData'
$resets = @{}     # entity -> count of changePropReset v=0.05

# The game keeps the log open for writing, so it must be opened shared-read.
$stream = [System.IO.File]::Open($Log, [System.IO.FileMode]::Open,
    [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
$reader = New-Object System.IO.StreamReader($stream)
try {
while ($null -ne ($line = $reader.ReadLine())) {
    if ($line.Length -lt 10) { continue }
    try { $j = $line | ConvertFrom-Json } catch { continue }
    $msg = $j.message -replace "`n", " "
    if ($msg -notmatch 'target acquired|bosshp: entity=|triggerDead: id=|boss lost: entity=|boss report:|changePropReset') { continue }
    $t = ToLocal $j.timestamp
    if ($afterTime -and $t -lt $afterTime) { continue }

    if ($msg -match '^target acquired: entity=(\d+) cfg=(\d+)') {
        $targets[$Matches[1]] = @{ cfg = [int]$Matches[2] }
        continue
    }
    if ($msg -match '^bosshp: entity=(\d+) hp=(\d+)/(\d+) tot=(\d+)/(\d+) idx=(\d+) lock=(\d+)/(\d+)') {
        $id = $Matches[1]; $cur = [double]$Matches[2]; $max = [double]$Matches[3]
        $bar = [int]$Matches[6]
        if (-not $hp.ContainsKey($id)) {
            $hp[$id] = @{ min = $cur; floorTicks = 0; bar = $bar; max = $max; lock = "$($Matches[7])/$($Matches[8])" }
        } else {
            $row = $hp[$id]
            if ($cur -lt $row.min) { $row.min = $cur }
            if ($bar -ne $row.bar) { $row.bar = $bar; $row.max = $max }
            $row.lock = "$($Matches[7])/$($Matches[8])"
        }
        # 9 % of the current bar is the expected floor (kBossFloor = 900)
        if ($max -gt 0 -and $cur -le ($max * 0.092)) { $hp[$id].floorTicks += 1 }
        continue
    }
    if ($msg -match '^triggerDead: id=(\d+)') {
        $id = $Matches[1]
        if (-not $dead.ContainsKey($id)) { $dead[$id] = 0 }
        $dead[$id]++
        continue
    }
    if ($msg -match '^boss report: entity=(\d+) cfg=(-?\d+) minHp=(-?\d+) floorTicks=(\d+)') {
        $id = $Matches[1]
        $hp[$id] = @{ min = [double]$Matches[3]; floorTicks = [int]$Matches[4]; bar = '?'; max = 0; lock = '?' }
        if (-not $targets.ContainsKey($id)) { $targets[$id] = @{ cfg = [int]$Matches[2] } }
        continue
    }
    if ($msg -match '^changePropReset: cfg=(\d+)0\d\d .*v=0\.050000') {
        $resets['reset' + $Matches[1]] = 1
        continue
    }
}
} finally { $reader.Dispose(); $stream.Dispose() }

# ---- print --------------------------------------------------------------------
$rows = foreach ($id in $targets.Keys) {
    $cfg = $targets[$id].cfg
    $h = $hp[$id]
    [pscustomobject]@{
        entity    = $id
        cfg       = $cfg
        minHp     = if ($h) { [int]$h.min } else { $null }
        barMax    = if ($h) { [int]$h.max } else { $null }
        floorPct  = if ($h -and $h.max -gt 0) { [math]::Round(100.0 * $h.min / $h.max, 1) } else { $null }
        floorTick = if ($h) { $h.floorTicks } else { $null }
        lock      = if ($h) { $h.lock } else { $null }
        deadCalls = if ($dead.ContainsKey($id)) { $dead[$id] } else { 0 }
        lost      = if ($lost.ContainsKey($id)) { $lost[$id] } else { "" }
    }
}

$rows | Sort-Object cfg, entity | Format-Table -AutoSize
""
"每行含义："
"  minHp/floorPct = 这场打到的最低血量 与 相对当前血条的百分比（目标 ≈ 9.0）"
"  floorTick      = 有多少个 bosshp 采样停在 9% 地板上（越大说明停留越久）"
"  deadCalls      = 这个 entity 的 triggerDead 次数（0 = 从未进入死亡流程）"
"  lock           = 最后一次 lockTotal/lockHpPercent（kBossFloor=900 时应为 900/900）"
