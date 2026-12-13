# Build a data-only 4x4 material pack from a locally provided Java client.
param([Parameter(Mandatory)][string]$Jar,
      [string]$Output = "$PSScriptRoot\..\resources\fallback-4x4.zip")
$ErrorActionPreference='Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName System.Drawing
$source=[IO.Compression.ZipFile]::OpenRead((Resolve-Path -LiteralPath $Jar).Path)
$temp=$Output+'.tmp-'+[guid]::NewGuid()
function New-Tile($image,[int]$width,[int]$height,[int]$sourceHeight,[bool]$nearest) {
  $bitmap=[Drawing.Bitmap]::new($width,$height,[Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g=[Drawing.Graphics]::FromImage($bitmap)
  $attr=[Drawing.Imaging.ImageAttributes]::new()
  try {
    $attr.SetWrapMode([Drawing.Drawing2D.WrapMode]::TileFlipXY)
    $g.CompositingMode='SourceCopy'
    $g.PixelOffsetMode='Half'
    $g.InterpolationMode=if($nearest){'NearestNeighbor'}else{'HighQualityBilinear'}
    $g.DrawImage($image,[Drawing.Rectangle]::new(0,0,$width,$height),0,0,$image.Width,$sourceHeight,[Drawing.GraphicsUnit]::Pixel,$attr)
    return $bitmap
  } finally { $g.Dispose(); $attr.Dispose() }
}
try {
  if(!$source.GetEntry('assets/minecraft/textures/block/stone.png')){throw 'Expected Minecraft Java client assets'}
  $zip=[IO.Compression.ZipFile]::Open($temp,'Create')
  $n=0
  try {
    foreach($entry in $source.Entries) {
      $name=$entry.FullName
      if($name -notmatch '^assets/minecraft/((models/block|blockstates)/[a-z0-9_./-]+\.json|textures/(block|item|entity|colormap|painting)/[a-z0-9_./-]+\.png)$'){continue}
      $new=$zip.CreateEntry($name,'Optimal')
      $new.LastWriteTime=[DateTimeOffset]::new(2000,1,1,0,0,0,[TimeSpan]::Zero)
      $read=$entry.Open(); $write=$new.Open()
      try {
        if($name.EndsWith('.json')) { $read.CopyTo($write); continue }
        $buffer=[IO.MemoryStream]::new()
        $read.CopyTo($buffer); $buffer.Position=0
        $src=[Drawing.Bitmap]::new($buffer)
        $small=$null; $sheet=$null
        try {
          if($name -match '/textures/(block|item)/') {
            # Static top frame for animated strips.
            $small=New-Tile $src 4 4 ([Math]::Min($src.Height,$src.Width)) $false
            $small.Save($write,[Drawing.Imaging.ImageFormat]::Png)
            ++$n
          } else {
            # Preserve pixel UVs on entity sheets. Each 16x16 region has 4x4 samples.
            $small=New-Tile $src ([Math]::Max(1,[int]($src.Width/4))) ([Math]::Max(1,[int]($src.Height/4))) $src.Height $false
            $sheet=New-Tile $small $src.Width $src.Height $small.Height $true
            $sheet.Save($write,[Drawing.Imaging.ImageFormat]::Png)
          }
        } finally {
          if($sheet){$sheet.Dispose()}
          if($small){$small.Dispose()}
          $src.Dispose(); $buffer.Dispose()
        }
      } finally { $read.Dispose(); $write.Dispose() }
    }
  } finally { $zip.Dispose() }
  [IO.File]::Copy($temp,$Output,$true)
  Write-Output "Generated $n 4x4 tiles in $Output"
} finally {
  $source.Dispose()
  if([IO.File]::Exists($temp)){[IO.File]::Delete($temp)}
}
