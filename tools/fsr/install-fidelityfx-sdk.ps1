# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
<#
.SYNOPSIS
Downloads the pieces of AMD's FidelityFX SDK that FSR needs: the FFX API headers and AMD's signed DLLs.

.DESCRIPTION
The files come from the FidelityFX SDK repository (GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) at the
commit of the pinned release tag, each checked against a pinned SHA-256 hash, the DLLs also against
AMD's Authenticode signature:

  - the FFX API headers (MIT): ffx_api.h, ffx_api_types.h, dx12/ffx_api_dx12.h, ffx_upscale.h;
  - amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll (FSR 4 and FSR 3.1), which
    the exe loads at run time from its folder. They are under AMD's license (docs\license.md):
    redistribution in binary form only, no reverse engineering, not the GPL.

The result is <OutDir>, by default external\fidelityfx-x64 (git-ignored), where CMake looks
(D3BFG_FIDELITYFX_ROOT points elsewhere). Run the configure again afterwards. Without it the
build has no FSR.

.EXAMPLE
tools\fsr\install-fidelityfx-sdk.ps1
#>
[CmdletBinding()]
param(
	[string] $OutDir
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'	# the progress bar makes Invoke-WebRequest many times slower
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$repoRoot = ( Resolve-Path ( Join-Path $PSScriptRoot '..\..' ) ).Path
if ( -not $OutDir ) { $OutDir = Join-Path $repoRoot 'external\fidelityfx-x64' }
$OutDir = [System.IO.Path]::GetFullPath( $OutDir )

# v2.4.0, a commit rather than the tag: a tag can move
$version = 'v2.4.0'
$source = 'https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX'
# the headers keep the SDK's layout: ffx_upscale.h includes ../../api/include/ffx_api.h
$files = @(
	@{ Path = 'api/include/ffx_api.h'; Sha256 = '4D9DCF243EF5EFBF03340A02F16B51A22053243A22E8A9A0B3CE91C26982B4BF' },
	@{ Path = 'api/include/ffx_api_types.h'; Sha256 = '53F07C113A9BA493F297656E4481B6539AED0AFC9F3CC8DA682AA477D270C46C' },
	@{ Path = 'api/include/dx12/ffx_api_dx12.h'; Sha256 = 'C9AFBC3C4C673723E9E5369A666F0FF54560543B5A93537F8FF453BF1C3BF530' },
	@{ Path = 'upscalers/include/ffx_upscale.h'; Sha256 = '13091E7FE5FD9C82B1FB7C044B9F08F664D9653F599D2EA500738709236FCA4D' },
	@{ Path = 'signedbin/amd_fidelityfx_loader_dx12.dll'; Sha256 = 'E2191D3C0828BE45EB8AFFD4E3EC0378F2293ADC345B772A7170EDCF3B021ECB'; Signed = $true },
	@{ Path = 'signedbin/amd_fidelityfx_upscaler_dx12.dll'; Sha256 = 'AAD4FCCCCB29084A655F9A4F9F613BD22C8C03FB4A0F8840148CC6543B4CCACE'; Signed = $true },
	@{ Path = 'docs/license.md'; Sha256 = '32357259B965D6A8001E9E508BA60EDA6034027C5923A7D226FFBAFF813C2BFB' }
)

$stampFile = Join-Path $OutDir 'versions.txt'
$stamp = "fidelityfx $version"
# the stamp alone does not do: a deleted or quarantined DLL is installed again
$missing = @( foreach ( $file in $files ) {
	$path = Join-Path $OutDir $file.Path
	if ( -not ( Test-Path $path ) ) { $path }
} )
if ( ( Test-Path $stampFile ) -and ( ( Get-Content $stampFile -Raw ).Trim() -eq $stamp ) -and $missing.Count -eq 0 ) {
	Write-Host "The FidelityFX SDK pieces are already in $OutDir"
	exit 0
}
foreach ( $path in $missing ) { Write-Host "missing: $path" }

# everything lands in a fresh folder first, so a failed check leaves no half install
$downloads = Join-Path $OutDir '.download'
if ( Test-Path $downloads ) { Remove-Item -Recurse -Force $downloads }
foreach ( $file in $files ) {
	$work = Join-Path $downloads $file.Path
	New-Item -ItemType Directory -Force ( Split-Path $work ) | Out-Null
	Write-Host "downloading $( $file.Path )"
	Invoke-WebRequest -Uri "$source/$( $file.Path )" -OutFile $work -UseBasicParsing
	$hash = ( Get-FileHash $work -Algorithm SHA256 ).Hash
	if ( $hash -ne $file.Sha256 ) {
		Write-Error "$( $file.Path ): SHA-256 $hash, expected $( $file.Sha256 )"
		exit 2
	}
	if ( $file.Signed ) {
		$signature = Get-AuthenticodeSignature $work
		if ( $signature.Status -ne 'Valid' -or $signature.SignerCertificate.Subject -notmatch '^CN=Advanced Micro Devices,' ) {
			Write-Error "$( $file.Path ) is not signed by AMD ($( $signature.Status ))"
			exit 2
		}
	}
}
foreach ( $file in $files ) {
	$target = Join-Path $OutDir $file.Path
	New-Item -ItemType Directory -Force ( Split-Path $target ) | Out-Null
	Copy-Item -Force -Path ( Join-Path $downloads $file.Path ) -Destination $target
}
Remove-Item -Recurse -Force $downloads
Set-Content -Path $stampFile -Value $stamp -Encoding ascii
Write-Host "The FidelityFX SDK $version pieces are in $OutDir; run cmake --preset vs2022-x64 again"
