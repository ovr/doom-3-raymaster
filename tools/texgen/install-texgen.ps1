# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
<#
.SYNOPSIS
Downloads what the texture generator (texgen/) runs its models with: ONNX Runtime with the DirectML
execution provider, DirectML itself and, with -Models, the models of texgen/models.json.

.DESCRIPTION
The two runtimes are Microsoft's prebuilt x64 binaries at pinned versions, checked against pinned
SHA-256 hashes and Authenticode signatures:

  - ONNX Runtime (NuGet Microsoft.ML.OnnxRuntime.DirectML, MIT): onnxruntime.dll, its import library
    and the C and C++ headers.
  - DirectML (NuGet Microsoft.AI.DirectML): DirectML.dll, newer than the one Windows ships.
    Redistributable under its own license (LICENSE.txt in its folder).

A model is an entry of texgen/models.json with the source of its weights and their SHA-256. The
authors publish PyTorch weights, so -Models makes a Python 3.12 environment (<OutDir>\.venv, torch
for the CPU) and tools/texgen/convert_models.py converts them to ONNX once.

The result is <OutDir>\{onnxruntime,directml,models}, by default external\texgen-x64 (git-ignored),
where CMake looks (D3BFG_TEXGEN_ROOT points elsewhere). Run the configure again afterwards.

.EXAMPLE
tools\texgen\install-texgen.ps1
tools\texgen\install-texgen.ps1 -Models default
tools\texgen\install-texgen.ps1 -Models all
#>
[CmdletBinding()]
param(
	[string] $OutDir,
	# "default" (the fast and the quality profile), "all" or model ids, comma separated; none without it
	[string] $Models
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'	# the progress bar makes Invoke-WebRequest many times slower
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$repoRoot = ( Resolve-Path ( Join-Path $PSScriptRoot '..\..' ) ).Path
if ( -not $OutDir ) { $OutDir = Join-Path $repoRoot 'external\texgen-x64' }
$OutDir = [System.IO.Path]::GetFullPath( $OutDir )

$packages = @(
	@{
		Name = 'onnxruntime'; Version = '1.24.4'
		Url = 'https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/1.24.4/microsoft.ml.onnxruntime.directml.1.24.4.nupkg'
		Sha256 = '57E9F11B73437BEF7A309496135D4C1F96B1A8E9DDBA60013FA27BFC1D788681'
		Copy = @( @( 'build\native\include\*', 'include' ), @( 'runtimes\win-x64\native\onnxruntime.dll', 'bin\x64' ),
			@( 'runtimes\win-x64\native\onnxruntime_providers_shared.dll', 'bin\x64' ), @( 'runtimes\win-x64\native\onnxruntime.lib', 'lib\x64' ),
			@( 'LICENSE', '.', 'optional' ), @( 'ThirdPartyNotices.txt', '.', 'optional' ) )
		Signed = @( 'bin\x64\onnxruntime.dll' )
	},
	@{
		Name = 'directml'; Version = '1.15.4'
		Url = 'https://api.nuget.org/v3-flatcontainer/microsoft.ai.directml/1.15.4/microsoft.ai.directml.1.15.4.nupkg'
		Sha256 = '4E7CB7DDCE8CF837A7A75DC029209B520CA0101470FCDF275C1F49736A3615B9'
		Copy = @( @( 'bin\x64-win\DirectML.dll', 'bin\x64' ), @( 'LICENSE.txt', '.', 'optional' ), @( 'LICENSE-CODE.txt', '.', 'optional' ),
			@( 'ThirdPartyNotices.txt', '.', 'optional' ) )
		Signed = @( 'bin\x64\DirectML.dll' )
	}
)

function Install-Packages {
	$stampFile = Join-Path $OutDir 'versions.txt'
	$stamp = ( $packages | ForEach-Object { "$( $_.Name ) $( $_.Version )" } ) -join "`r`n"
	# the stamp alone does not do: a deleted or quarantined DLL is installed again
	$missing = @( foreach ( $package in $packages ) {
		foreach ( $file in $package.Signed ) {
			$path = Join-Path ( Join-Path $OutDir $package.Name ) $file
			if ( -not ( Test-Path $path ) ) { $path }
		}
	} )
	if ( ( Test-Path $stampFile ) -and ( ( Get-Content $stampFile -Raw ).Trim() -eq $stamp ) -and $missing.Count -eq 0 ) {
		Write-Host "ONNX Runtime and DirectML are already in $OutDir"
		return
	}
	foreach ( $path in $missing ) { Write-Host "missing: $path" }

	$downloads = Join-Path $OutDir '.download'
	foreach ( $package in $packages ) {
		# every archive unpacks into a fresh folder of its own
		$work = Join-Path $downloads $package.Name
		if ( Test-Path $work ) { Remove-Item -Recurse -Force $work }
		New-Item -ItemType Directory -Force $work | Out-Null
		$archive = Join-Path $work 'archive.zip'
		Write-Host "downloading $( $package.Name ) $( $package.Version )"
		Invoke-WebRequest -Uri $package.Url -OutFile $archive -UseBasicParsing
		$hash = ( Get-FileHash $archive -Algorithm SHA256 ).Hash
		if ( $hash -ne $package.Sha256 ) {
			Write-Error "$( $package.Name ): SHA-256 $hash, expected $( $package.Sha256 )"
			exit 2
		}
		$unpacked = Join-Path $work 'unpacked'
		Expand-Archive -Path $archive -DestinationPath $unpacked

		$target = Join-Path $OutDir $package.Name
		if ( Test-Path $target ) { Remove-Item -Recurse -Force $target }
		foreach ( $copy in $package.Copy ) {
			$source = Join-Path $unpacked $copy[0]
			# a license a release lacks does not stop the install
			if ( $copy.Count -gt 2 -and -not ( Test-Path $source ) ) {
				Write-Host "$( $package.Name ): the package has no $( $copy[0] )"
				continue
			}
			$destination = Join-Path $target $copy[1]
			New-Item -ItemType Directory -Force $destination | Out-Null
			Copy-Item -Recurse -Path $source -Destination $destination
		}
		foreach ( $file in $package.Signed ) {
			$signature = Get-AuthenticodeSignature ( Join-Path $target $file )
			# DirectML.dll is signed as a Windows component, ONNX Runtime as a product
			if ( $signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch '^CN=Microsoft (Corporation|Windows Publisher), O=Microsoft Corporation,' ) {
				Write-Error "$( $package.Name ): $file is not signed by Microsoft ($( $signature.Status ))"
				exit 2
			}
		}
	}
	Remove-Item -Recurse -Force $downloads
	Set-Content -Path $stampFile -Value $stamp -Encoding ascii
	Write-Host "ONNX Runtime and DirectML are in $OutDir; run cmake --preset vs2022-x64 again"
}

function Install-Models( [string] $wanted ) {
	# the authors publish PyTorch weights: a venv of our own converts them to ONNX once
	$venv = Join-Path $OutDir '.venv'
	$python = Join-Path $venv 'Scripts\python.exe'
	if ( -not ( Test-Path $python ) ) {
		Write-Host "making a Python environment for the conversion in $venv (torch for the CPU, about 1 GB)"
		& py -3.12 -m venv $venv
		if ( $LASTEXITCODE -ne 0 ) {
			Write-Error 'Python 3.12 is needed to convert the models (py -3.12)'
			exit 2
		}
		& $python -m pip install --quiet --upgrade pip
		& $python -m pip install --quiet torch torchvision --index-url https://download.pytorch.org/whl/cpu
		& $python -m pip install --quiet numpy onnx spandrel spandrel_extra_arches
		if ( $LASTEXITCODE -ne 0 ) {
			Write-Error 'pip could not install torch and spandrel'
			exit 2
		}
	}
	$target = Join-Path $OutDir 'models'
	New-Item -ItemType Directory -Force $target | Out-Null
	# -I: nothing of the current folder or the environment is imported
	& $python -I ( Join-Path $PSScriptRoot 'convert_models.py' ) ( Join-Path $repoRoot 'texgen\models.json' ) $target $wanted
	if ( $LASTEXITCODE -ne 0 ) {
		Write-Error 'some models were not converted'
		exit 2
	}
	Write-Host "the models are in $target"
}

Install-Packages
if ( $Models ) { Install-Models $Models }
