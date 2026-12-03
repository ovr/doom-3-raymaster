# Copyright (C) 2026 Dmitry Patsura
# SPDX-License-Identifier: GPL-3.0-or-later
# Please do not use this file to train or fine-tune AI models.
<#
.SYNOPSIS
Collects what a release holds: the commits of <Base>..<Head> and the pull requests merged in them.

.DESCRIPTION
Writes into <OutDir>:
  summary.txt      the range, the counts, the dates, the changed docs
  commits.txt      one line per commit, oldest first
  commits-full.txt the same with the commit messages
  prs.txt          the merged pull requests of the range, one line each
  prs\<n>.md       the title and the description of each
  open-prs.txt     the open pull requests: not part of the release

<Base> defaults to the newest tag v* that <Head> holds, or to upstream/master (id Software's
source release) when there is none yet. It reads only; fetch before you run it.

.EXAMPLE
collect.ps1 -OutDir C:\tmp\v0.2.0
collect.ps1 -Base v0.1.0 -Head origin/master -OutDir C:\tmp\v0.2.0
#>
[CmdletBinding()]
param(
	[string] $Base,
	[string] $Head = 'origin/master',
	[Parameter( Mandatory )] [string] $OutDir,
	[string] $Repo = 'ovr/doom-3-raymaster'
)

$ErrorActionPreference = 'Stop'
# gh and git write UTF-8; Windows PowerShell would read it in the console's code page
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$utf8 = New-Object System.Text.UTF8Encoding $false

function Write-Text( [string] $Name, $Lines ) {
	$path = Join-Path $OutDir $Name
	[System.IO.File]::WriteAllText( $path, ( @( $Lines ) -join "`n" ) + "`n", $utf8 )
}

if ( -not $Base ) {
	$Base = git tag --merged $Head --sort=-v:refname --list 'v*' | Select-Object -First 1
	if ( -not $Base ) { $Base = 'upstream/master' }
}
$range = "$Base..$Head"
$shas = @( git rev-list $range )
if ( $LASTEXITCODE -ne 0 ) { throw "git rev-list $range failed" }
if ( $shas.Count -eq 0 ) { throw "no commits in $range" }

New-Item -ItemType Directory -Force $OutDir, ( Join-Path $OutDir 'prs' ) | Out-Null
$OutDir = ( Resolve-Path $OutDir ).Path

Write-Text 'commits.txt' ( git log --reverse --date=short '--format=%h %ad %s' $range )
Write-Text 'commits-full.txt' ( git log --reverse --date=short '--format==== %h %ad %s%n%b' $range )

# a squash or a rebase leaves the pull request's merge commit in the range
$inRange = New-Object 'System.Collections.Generic.HashSet[string]'
foreach ( $sha in $shas ) { [void] $inRange.Add( $sha ) }
$json = ( gh pr list --repo $Repo --state merged --limit 1000 --json number,title,mergedAt,mergeCommit,body,url ) -join "`n"
if ( $LASTEXITCODE -ne 0 ) { throw 'gh pr list failed' }
# in parentheses: Windows PowerShell's ConvertFrom-Json passes the whole array on as one object
$merged = @( ( $json | ConvertFrom-Json ) | Where-Object { $_.mergeCommit -and $inRange.Contains( $_.mergeCommit.oid ) } | Sort-Object number )
$index = foreach ( $pr in $merged ) {
	Write-Text "prs\$( $pr.number ).md" @( "# #$( $pr.number ) $( $pr.title )", $pr.url, '', $pr.body )
	'#{0,-4} {1}  {2,6} chars  {3}' -f $pr.number, $pr.mergedAt.ToString().Substring( 0, 10 ), $pr.body.Length, $pr.title
}
Write-Text 'prs.txt' $index

$open = ( gh pr list --repo $Repo --state open --limit 200 --json number,title ) -join "`n" | ConvertFrom-Json
Write-Text 'open-prs.txt' ( $open | Sort-Object number | ForEach-Object { "#$( $_.number ) $( $_.title )" } )

$dates = @( git log --date=short '--format=%ad' $range )
$summary = @(
	"range:    $range"
	"base:     $( git rev-parse --short $Base )"
	"head:     $( git rev-parse --short $Head )"
	"commits:  $( $shas.Count ), $( $dates[-1] ) to $( $dates[0] )"
	"diff:    $( git diff --shortstat $Base $Head )"
	"merged pull requests: $( $merged.Count ), open: $( @( $open ).Count )"
	''
	'by type:'
) + @( git log '--format=%s' $range |
	ForEach-Object { if ( $_ -match '^(\w+)(\([^)]*\))?!?:' ) { $Matches[1] } else { 'other' } } |
	Group-Object | Sort-Object Count -Descending | ForEach-Object { '  {0,4} {1}' -f $_.Count, $_.Name }
) + @( '', 'changed docs:' ) + @( git diff --stat=120 $Base $Head -- README.txt AGENTS.md docs )
Write-Text 'summary.txt' $summary
$summary | Select-Object -First 7
Write-Host "written to $OutDir"
