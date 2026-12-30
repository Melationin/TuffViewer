# PowerShell 7+. GCC, Ninja, Vulkan SDK and NSIS 3 must be available.
param([string]$BuildDir="$PSScriptRoot\..\build-gcc",
      [string]$OutputDir="$PSScriptRoot\..\..\release",
      [string]$MakeNSIS="makensis.exe",[int]$Jobs=5)
$ErrorActionPreference="Stop"
$src=(Get-Item "$PSScriptRoot\..").FullName
$build=[IO.Path]::GetFullPath($BuildDir)
$release=[IO.Path]::GetFullPath($OutputDir)
$compiler=(Get-Command $MakeNSIS -CommandType Application).Source
$version=[regex]::Match([IO.File]::ReadAllText("$src\CMakeLists.txt"),'project\(tuff_dda_renderer VERSION ([0-9.]+)').Groups[1].Value
if(!$version){throw 'Cannot determine version'}
$prefix="TuffViewer-$version-win-x64"
$stage=Join-Path $build ("stage-"+[guid]::NewGuid())
$sourceName="TuffViewer-$version-source.zip"
$files=@($sourceName)
[void][IO.Directory]::CreateDirectory($release)
[void][IO.Directory]::CreateDirectory($stage)
foreach($withOidn in @($true,$false)){
  $edition=if($withOidn){'with-oidn'}else{'no-oidn'}
  $editionBuild=if($withOidn){$build}else{"$build-no-oidn"}
  $payload=Join-Path $stage "$edition\TuffViewer"
  $removeList=Join-Path $stage "$edition.nsh"
  $portableName="$prefix-$edition-portable.zip"
  $setupName="$prefix-$edition-setup.exe"
  $files+=@($portableName,$setupName)
  cmake -S $src -B $editionBuild -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ -DCMAKE_C_COMPILER=gcc "-DTUFF_WITH_OIDN=$withOidn"
  if($LASTEXITCODE){throw 'CMake configure failed'}
  cmake --build $editionBuild --target tuff_viewer tuff_dda_render TuffThumb TuffThumbnail MaterialSetup --parallel $Jobs
  if($LASTEXITCODE){throw 'Build failed'}
  cmake --install $editionBuild --prefix $payload --component Viewer
  if($LASTEXITCODE){throw 'Staging failed'}
  foreach ($file in 'tuff_viewer.exe','tuff_dda_render.exe','docs/Renderer.md','shaders/raymarch_parallel.comp.spv','shaders/raymarch_single.comp.spv') {
    if (!(Test-Path -LiteralPath (Join-Path $payload $file) -PathType Leaf)) { throw "Missing $file in $edition" }
  }
  $items=Get-ChildItem -LiteralPath $payload -Recurse -File
  $shaders=@($items | Where-Object Extension -eq '.spv')
  foreach ($base in 'raymarch_parallel.comp','raymarch_single.comp','dda_entities_single','dda_entities_multi','pathtrace_parallel.comp','path_query_parallel.comp') {
    if ("display_${base}.spv" -notin $shaders.Name) { throw "Missing display shader $base" }
  }
  if ($shaders.Count -ne (20+[int]$withOidn) -or 'composite.comp.spv' -notin $shaders.Name -or 'entity_query.frag.spv' -notin $shaders.Name -or 'entity_bvh.frag.spv' -notin $shaders.Name -or 'entity_glass.frag.spv' -notin $shaders.Name -or
      'dda_entities_single.spv' -notin $shaders.Name -or 'dda_entities_multi.spv' -notin $shaders.Name -or
      'pathtrace_parallel.comp.spv' -notin $shaders.Name -or 'path_query_parallel.comp.spv' -notin $shaders.Name -or
      ('path_oidn_guides.comp.spv' -in $shaders.Name) -ne $withOidn -or
      (Test-Path -LiteralPath "$payload\oidn") -ne $withOidn){throw "Unexpected resources for $edition"}
  if($items | Where-Object Extension -in '.jar','.litematic','.nbt','.schem'){throw 'Unexpected client or projection'}
  $remove=foreach($item in $items) {
    'Delete "$INSTDIR\'+[IO.Path]::GetRelativePath($payload,$item.FullName)+'"'
  }
  $remove+=Get-ChildItem -LiteralPath $payload -Directory -Recurse | Sort-Object FullName -Descending |
    ForEach-Object { 'RMDir "$INSTDIR\'+[IO.Path]::GetRelativePath($payload,$_.FullName)+'"' }
  [IO.File]::WriteAllLines($removeList,[string[]]$remove,[Text.UTF8Encoding]::new($true))
  if($withOidn) {
    # The second installer can replace a full build in place. Remove only files
    # that are in the full payload and belong to the denoiser.
    $extras=$remove | Where-Object { $_.Contains('\oidn\') -or $_.Contains('\shaders\path_oidn_guides.comp.spv') }
    [IO.File]::WriteAllLines("$stage\RemoveOidn.nsh",[string[]]$extras,[Text.UTF8Encoding]::new($true))
  }
  & $compiler /V2 "/DWITH_OIDN=$([int]$withOidn)" "/DREMOVE_OIDN=$stage\RemoveOidn.nsh" /INPUTCHARSET UTF8 "/DVERSION=$version" "/DOUTPUT=$stage\$setupName" "/DPAYLOAD=$payload" "/DHELPER=$editionBuild\MaterialSetup.exe" "/DREMOVE_LIST=$removeList" "$PSScriptRoot\setup.nsi"
  if($LASTEXITCODE){throw 'NSIS compile failed'}
  [IO.Compression.ZipFile]::CreateFromDirectory($payload,"$stage\$portableName",'Optimal',$true)
}
# Only ship the project inputs. Never include local builds, client JARs or test output.
$archive=[IO.Compression.ZipFile]::Open("$stage\$sourceName",'Create')
try {
  foreach($name in @('src','include','icons','shaders','third_party','tests','docs','packaging','resources','LICENSE','CMakeLists.txt','CMakePresets.json','README.md','.gitignore')){
    foreach($item in (Get-ChildItem -LiteralPath "$src\$name" -File -Force -Recurse | Where-Object { $_.Directory.Name -ne "__pycache__" } | Sort-Object FullName)){
      if($item.Extension -in '.jar','.litematic','.nbt','.schem','.pyc','.obj','.exe','.log','.tmp'){throw "Unwanted input: $item"}
      $relative=[IO.Path]::GetRelativePath($src,$item.FullName).Replace('\','/')
      [void][IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive,$item.FullName,"TuffViewer/$relative",'Optimal')
    }
  }
} finally {$archive.Dispose()}
$hashes=foreach($file in $files){
  Copy-Item -LiteralPath "$stage\$file" -Destination "$release\$file" -Force
  (Get-FileHash -LiteralPath "$release\$file" -Algorithm SHA256).Hash.ToLowerInvariant()+'  '+$file
}
$hashes | Set-Content -LiteralPath "$release\SHA256SUMS.txt" -Encoding ascii
Write-Output $hashes
Write-Output "Staged files: $stage"
