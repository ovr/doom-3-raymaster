# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
<#
.SYNOPSIS
Packs a Release build into the archives of a GitHub release.

.DESCRIPTION
Writes two archives into <OutDir> (default build\release):
  doom-3-raymaster-<Version>-win-x64.zip      the game and the editor, to unpack over a retail DOOM 3 BFG install
  doom-3-raymaster-<Version>-win-x64-pdb.zip  their debug symbols

Only the listed files are taken: the build folder also holds the tests and d3d10warp.dll, whose
license allows testing with it, not shipping it. The game data is not in the repository and not
in the archive. A missing file stops the script, so a release is never incomplete;
-AllowIncomplete turns that into a warning for the parts a local build may lack (FFmpeg, FSR, Qt).

.EXAMPLE
tools\package-release.ps1 -Version v0.1.0
tools\package-release.ps1 -Version test -AllowIncomplete
#>
[CmdletBinding()]
param(
	[Parameter( Mandatory )] [string] $Version,
	[string] $BuildDir,
	[string] $OutDir,
	[switch] $AllowIncomplete
)

$ErrorActionPreference = 'Stop'
$repoRoot = ( Resolve-Path ( Join-Path $PSScriptRoot '..' ) ).Path
if ( -not $BuildDir ) { $BuildDir = Join-Path $repoRoot 'build\vs2022-x64\bin\Release' }
if ( -not $OutDir ) { $OutDir = Join-Path $repoRoot 'build\release' }
$BuildDir = [System.IO.Path]::GetFullPath( $BuildDir )
$OutDir = [System.IO.Path]::GetFullPath( $OutDir )

# a branch name or a tag with a slash must not become a path
$name = 'doom-3-raymaster-' + ( $Version -replace '[^A-Za-z0-9._-]', '-' ) + '-win-x64'
$stage = Join-Path $OutDir $name
$symbols = Join-Path $OutDir "$name-pdb"
foreach ( $path in $stage, $symbols, "$stage.zip", "$symbols.zip" ) {
	if ( Test-Path $path ) { Remove-Item $path -Recurse -Force }
}
New-Item -ItemType Directory -Force $stage, $symbols | Out-Null

$script:missing = @()
function Copy-Listed( [string] $From, [string] $To, [string[]] $Files, [switch] $Optional ) {
	foreach ( $file in $Files ) {
		$source = Join-Path $From $file
		if ( -not ( Test-Path $source ) ) {
			if ( $Optional -and $AllowIncomplete ) {
				Write-Warning "left out: $file"
			} else {
				$script:missing += $source
			}
			continue
		}
		$target = Join-Path $To $file
		New-Item -ItemType Directory -Force ( Split-Path $target ) | Out-Null
		Copy-Item $source $target -Recurse -Force
	}
}

# the binaries
Copy-Listed $BuildDir $stage 'Doom3BFG.exe', 'Doom3Editor.exe', 'dxcompiler.dll', 'dxil.dll', 'D3D12\D3D12Core.dll', 'D3D12\d3d12SDKLayers.dll'
Copy-Listed $BuildDir $stage -Optional 'amd_fidelityfx_loader_dx12.dll', 'amd_fidelityfx_upscaler_dx12.dll',
	'avformat-61.dll', 'avcodec-61.dll', 'avutil-59.dll', 'editor'
Copy-Listed $BuildDir $symbols 'Doom3BFG.pdb', 'Doom3Editor.pdb'
$editorPdb = Join-Path $stage 'editor\Doom3EditorUI.pdb'
if ( Test-Path $editorPdb ) {
	New-Item -ItemType Directory -Force ( Join-Path $symbols 'editor' ) | Out-Null
	Move-Item $editorPdb ( Join-Path $symbols 'editor\Doom3EditorUI.pdb' )
}
if ( -not ( Test-Path ( Join-Path $stage 'editor\Doom3EditorUI.dll' ) ) ) {
	if ( $AllowIncomplete ) { Write-Warning 'left out: editor\Doom3EditorUI.dll' } else { $script:missing += 'editor\Doom3EditorUI.dll' }
}

# the data of the repository the exe reads from base\; shaders\include\nrd comes from the configure
Copy-Listed $repoRoot $stage 'base\shaders', 'base\vdemos', 'base\maps\rt', 'base\textures\rt'
$materials = Join-Path $stage 'base\materials'
New-Item -ItemType Directory -Force $materials | Out-Null
Copy-Item ( Join-Path $repoRoot 'base\materials\rt_*.mtr' ) $materials -Force
Copy-Item ( Join-Path $repoRoot 'base\materials\hdr.mtr' ) $materials -Force
# the decl files of base\def, base\particles and base\materials: new decls and decl patches, as run-vdemos.ps1 deploys them
foreach ( $folder in 'def', 'particles', 'materials' ) {
	$source = Join-Path $repoRoot "base\$folder"
	if ( Test-Path $source ) {
		$target = Join-Path $stage "base\$folder"
		New-Item -ItemType Directory -Force $target | Out-Null
		Get-ChildItem $source -File | ForEach-Object { Copy-Item $_.FullName $target -Force }
	}
}

# the licenses: ours, and each third party's under its own name
Copy-Listed $repoRoot $stage 'README.txt', 'COPYING.txt'
$licenses = Join-Path $stage 'licenses'
New-Item -ItemType Directory -Force $licenses | Out-Null
$thirdParty = [ordered]@{
	'zlib.txt'                    = 'third_party\zlib\LICENSE'
	'NRD.txt'                     = 'third_party\NRD\LICENSE.txt'
	'MathLib.txt'                 = 'third_party\MathLib\LICENSE.txt'
	'FidelityFX-SDK.md'           = 'third_party\FidelityFX-SDK\docs\license.md'
	'FidelityFX-SDK-3rdparty.md'  = 'third_party\FidelityFX-SDK\3rdpartynotice.md'
	'DirectX-Agility-SDK.txt'     = 'external\d3d12-x64\agility\LICENSE.txt'
	'DirectXShaderCompiler-MS.txt'   = 'external\d3d12-x64\dxc\LICENSE-MS.txt'
	'DirectXShaderCompiler-LLVM.txt' = 'external\d3d12-x64\dxc\LICENSE-LLVM.txt'
	'DirectXShaderCompiler-MIT.txt'  = 'external\d3d12-x64\dxc\LICENCE-MIT.txt'
}
foreach ( $entry in $thirdParty.GetEnumerator() ) {
	$source = Join-Path $repoRoot $entry.Value
	if ( Test-Path $source ) {
		Copy-Item $source ( Join-Path $licenses $entry.Key ) -Force
	} elseif ( $AllowIncomplete ) {
		Write-Warning "left out: $( $entry.Value )"
	} else {
		$script:missing += $source
	}
}

if ( $script:missing.Count -gt 0 ) {
	Write-Error ( "missing, the release would be incomplete:`n  " + ( $script:missing -join "`n  " ) )
	exit 1
}
if ( Get-ChildItem $stage -Recurse -Filter 'd3d10warp.dll' ) {
	Write-Error 'd3d10warp.dll must not be shipped'
	exit 1
}

Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
foreach ( $folder in $stage, $symbols ) {
	# entry by entry: Windows PowerShell's CreateFromDirectory writes backslashes into the names
	$zip = [System.IO.Compression.ZipFile]::Open( "$folder.zip", [System.IO.Compression.ZipArchiveMode]::Create )
	try {
		foreach ( $file in Get-ChildItem $folder -Recurse -File ) {
			$entry = $file.FullName.Substring( $folder.Length + 1 ).Replace( '\', '/' )
			[System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile( $zip, $file.FullName, $entry, [System.IO.Compression.CompressionLevel]::Optimal ) | Out-Null
		}
	} finally {
		$zip.Dispose()
	}
	Remove-Item $folder -Recurse -Force
	Write-Host ( '{0}  {1:N1} MB' -f "$folder.zip", ( ( Get-Item "$folder.zip" ).Length / 1MB ) )
}
