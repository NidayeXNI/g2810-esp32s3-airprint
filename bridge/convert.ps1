param(
  [Parameter(Mandatory = $true)][string]$InFile,
  [Parameter(Mandatory = $true)][string]$OutFile,
  [string]$Kind = '',
  [string]$StatusFile = ''
)

# G2810 Office -> PDF converter.
# Tries WPS COM first (kwps/ket/kwpp), then falls back to MS Office 2021.
# All output is ASCII "OK|<progid>|<bytes>" or "ERR|<message>" for easy parsing by Python.
# 同时写入 -StatusFile（无控制台宿主时 stdout 可能丢失，文件方式是权威结果）。
$ErrorActionPreference = 'Stop'
# 让 COM 异常信息以 UTF-8 输出，避免 Python 端解码成乱码；无控制台句柄时该设置可能抛错，忽略之
try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}

function Emit-Result([string]$text, [int]$code) {
  if ($StatusFile) {
    try {
      [System.IO.File]::WriteAllText($StatusFile, $text, (New-Object System.Text.UTF8Encoding($false)))
    } catch {}
  }
  try { Write-Output $text } catch {}
  exit $code
}

$ext = [System.IO.Path]::GetExtension($InFile).ToLowerInvariant()
if (-not $Kind) {
  if ($ext -in @('.doc', '.docx', '.wps', '.rtf')) { $Kind = 'word' }
  elseif ($ext -in @('.xls', '.xlsx', '.et', '.csv')) { $Kind = 'excel' }
  elseif ($ext -in @('.ppt', '.pptx', '.dps')) { $Kind = 'ppt' }
  else { Emit-Result "ERR|unsupported extension $ext" 1 }
}
if (-not (Test-Path -LiteralPath $InFile)) { Emit-Result "ERR|input not found" 1 }

function Convert-Word($progid) {
  $app = New-Object -ComObject $progid
  try {
    $app.Visible = $false
    $app.DisplayAlerts = 0
    $doc = $app.Documents.Open($InFile, $false, $true)
    try {
      # 17 = wdExportFormatPDF
      try { $doc.ExportAsFixedFormat($OutFile, 17) }
      catch { $doc.SaveAs($OutFile, 17) }
    } finally { $doc.Close(0) }
  } finally { $app.Quit() }
}

function Convert-Excel($progid) {
  $app = New-Object -ComObject $progid
  try {
    $app.Visible = $false
    $app.DisplayAlerts = $false
    $wb = $app.Workbooks.Open($InFile, 0, $true)
    try {
      # 关键：不能沿用表格自带的页面设置导出（常见为 A3 纸 + 固定 61% 缩放 + 居中，
      # 导出的 PDF 表格只占页宽 60% 左右，控制台再缩放就会“留白过大、字太小”）。
      # 这里对每个可见工作表统一改成：A4 纸、保留原纸张方向、按“1 页宽”自动缩放
      # （行数多时可向下分页，打印标题行仍由工作簿的 Print_Titles 保持）、窄页边距、水平居中。
      foreach ($ws in $wb.Worksheets) {
        try {
          if ($ws.Visible -ne -1) { continue }      # 只处理可见工作表 (-1 = xlSheetVisible)
          $ps = $ws.PageSetup
          if (-not $ps) { continue }
          $orient = $ps.Orientation
          if ($orient -ne 1 -and $orient -ne 2) { $orient = 2 }   # 1=纵向 2=横向；异常值按横向（表格多为宽表）
          $ps.PaperSize = 9          # xlPaperA4
          $ps.Orientation = $orient
          $ps.Zoom = $false          # 关闭手工缩放，改用 FitToPages
          $ps.FitToPagesWide = 1     # 整表缩到 1 页宽
          $ps.FitToPagesTall = $false # 高度自动分页
          $ps.LeftMargin = $app.InchesToPoints(0.25)
          $ps.RightMargin = $app.InchesToPoints(0.25)
          $ps.TopMargin = $app.InchesToPoints(0.3)
          $ps.BottomMargin = $app.InchesToPoints(0.3)
          $ps.CenterHorizontally = $true
          $ps.CenterVertically = $false
        } catch {}
      }
      # 0 = xlTypePDF
      $wb.ExportAsFixedFormat(0, $OutFile)
    } finally { $wb.Close($false) }
  } finally { $app.Quit() }
}

function Convert-Ppt($progid) {
  $app = New-Object -ComObject $progid
  try {
    # MS PowerPoint 明确禁止 Visible=$false（Invalid request），WPS kwpp 也对此敏感；
    # 因此不隐藏窗口，仅尝试最小化，避免 COM 直接失败
    try { $app.WindowState = 3 } catch {}
    # PowerPoint 的 Presentations.Open 要求 WithWindow=$true，否则报 E_FAIL；
    # 先按兼容参数打开，失败再用最简参数重试
    try {
      $prs = $app.Presentations.Open($InFile, $true, $false, $true)
    } catch {
      $prs = $app.Presentations.Open($InFile)
    }
    try {
      # 32 = ppSaveAsPDF；ExportAsFixedFormat 2 = ppFixedFormatTypePDF
      try { $prs.SaveAs($OutFile, 32) }
      catch { $prs.ExportAsFixedFormat($OutFile, 2) }
    } finally { $prs.Close() }
  } finally { $app.Quit() }
}

$progs = switch ($Kind) {
  'word'  { @('kwps.Application', 'Word.Application') }
  'excel' { @('Excel.Application', 'ket.Application') }   # Excel 优先：WPS(ket) 的“1 页宽自动高”导 PDF 会把跨页行截断丢内容
  'ppt'   { @('kwpp.Application', 'PowerPoint.Application') }
  default { Emit-Result "ERR|unknown kind $Kind" 1 }
}
$fn = switch ($Kind) {
  'word'  { 'Convert-Word' }
  'excel' { 'Convert-Excel' }
  'ppt'   { 'Convert-Ppt' }
}

$errors = @()
foreach ($p in $progs) {
  if (-not ([Type]::GetTypeFromProgID($p))) { continue }
  try {
    & $fn $p
    if (Test-Path -LiteralPath $OutFile) {
      $len = (Get-Item -LiteralPath $OutFile).Length
      if ($len -gt 100) { Emit-Result "OK|$p|$len" 0 }
    }
    throw 'no PDF produced'
  } catch {
    $errors += "$p : $($_.Exception.Message)"
    if (Test-Path -LiteralPath $OutFile) { Remove-Item -LiteralPath $OutFile -Force -ErrorAction SilentlyContinue }
  }
}
Emit-Result ('ERR|' + ($errors -join ' ; ')) 1
