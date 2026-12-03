---
name: release-notes
description: Write the release notes of a Doom 3 Raymaster release into docs/releases/<tag>.md from the commits and merged pull requests since the last tag, and publish the GitHub release when the user says so. Use when the user asks for release notes, a changelog, "what's new", or to prepare, draft or cut a release or a tag vX.Y.Z ("подготовь release notes", "подготовь релиз", "что вошло в релиз").
argument-hint: "<tag, e.g. v0.2.0> [base ref]"
---

# Release notes

The notes of a release are `docs/releases/<tag>.md`: one file per tag, in English, in the repository. The GitHub release takes its text from that file. `docs/releases/v0.1.0.md` is the model of the tone and the layout.

A release is cut from `origin/master`, never from a feature branch or the local `master`, which may be behind.

## 1. Collect

```
git fetch origin --tags
powershell -NoProfile -ExecutionPolicy Bypass -File .claude\skills\release-notes\collect.ps1 -OutDir <scratch>\<tag>
```

- The base is the newest tag `v*` on `origin/master`; without a tag it is `upstream/master`, id Software's source release. `-Base <ref>` and `-Head <ref>` override both.
- No tag given: propose the next one. The minor number rises for features, the patch number for fixes only.
- Read `summary.txt`, `commits.txt` and `prs.txt` first, then the `prs\<n>.md` of every pull request. The descriptions hold what the titles do not: the numbers, the cvars, the known gaps. For the long ones the top, the tables and the sections named Known, Open or Not tested are enough.
- Commits that belong to no pull request (straight to master) are in `commits-full.txt` only: go through them too.
- `open-prs.txt` lists what is not merged. None of it goes into the notes, even when its code is in the local checkout.

## 2. Write

The reader is someone who wants to play the build. Say what they see and what they have to do; the internals get a line at most.

**Write to make the reader want to try it** (the user, 2026-12-03). The notes sell the release's coolest features and improvements; they are not a changelog.

- Open with a hook: two or three sentences on why this release is worth a download, then the best picture. No "this release contains".
- A heading names what the player gets, not the technique: "Screens and lamps that really glow", not "Emissive surfaces"; "As smooth as your monitor", not "Decoupled tics".
- Under it: what it was like before, what it is like now, where to switch it. Speak to the reader ("your GPU", "turn on"). Two to four sentences, then the picture.
- The technique's name (DXR, NRD, HLSL, the render graph) stays out, unless the player knows the feature by it (ray tracing, HDR, TAA, FSR).
- Lively, but only true things: no superlative the game cannot show ("stunning", "next-gen", "blazing"), no promise of a frame rate, nothing the sources do not say. What the picture shows is the proof.
- Small improvements go into "Also new" as one line each, worded as the player's gain.


Layout, leaving out a section that would be empty:

1. `# Doom 3 Raymaster <tag>`, one or two sentences on what this release is, and the best picture.
2. **The highlights, best first** (section 3), one heading each, grouped by what the player gets (ray tracing, the image, the frame rate, the editor, the console), not by commit type. Each names its switch in Settings > System or its cvar, and its default.
3. **Also new** and the fixes worth a line: the bug as the player met it, not the function that had it.
4. **What you need** and **Install**: for the first release, and later only when they changed (a new requirement, a new DLL, saves that no longer load).
5. **Known issues**.

Never in the notes (the user, 2026-12-03):

- **Licenses.** No section and no line on the GPL, NRD's, AMD's, Qt's or anyone's terms: `README.txt` and the archive's `licenses/` hold them.
- **Pull requests.** No list of them, no `#N` after a feature, no "from #14" beside a number, no compare link. The pull requests are a source to read, not something to cite.
- **Statistics.** No count of commits, pull requests, files or lines, and no dates of the range.
- **A section for developers.** No "For developers", "Under the hood" or "Internals": nothing on the build system, the language standard, CI, the tests, the tools, the docs or how the renderer is built inside. The notes are for someone who plays; a developer reads `README.txt`, `AGENTS.md` and `docs/`.
- **How the pictures were made.** No command, demo name, map, resolution or build that would give the same frames, and no line saying how they were taken. A picture has its caption and nothing else.

Rules:

- **The end state, not the journey.** What was added and removed again inside the range (a filter that NRD replaced, MSAA, the OpenGL switch) is not a feature; say what is there at the head. A fix of something this same range introduced is not listed.
- **Nothing that the sources do not say.** A number comes from a pull request or `research/perf.md`, with its setup beside it: resolution, GPU, scene. No number without one, and none rounded into a slogan ("2x faster").
- **Check every name at the head**: a cvar, a menu row or a file may have been renamed since its pull request.
  `git grep -l -F '"r_fsr"' origin/master -- neo` finds a cvar; the menu rows are in `neo/d3xp/menus/MenuScreen_Shell_SystemOptions.cpp`.
- **Known issues** come from the pull requests' own sections. Drop one that a later commit fixed or that only a developer meets. Read `README.txt`'s "Not included" too.
- **Breaking for the player** goes first in its section and says what to do: saves refused, a cvar removed, a GPU no longer supported, a new file to copy.
- The archives are named by `tools/package-release.ps1`: `doom-3-raymaster-<tag>-win-x64.zip` and `...-win-x64-pdb.zip`. Read the script when the notes say what the archive holds.
- Plain sentences, one idea each, as in the commit messages. No file lists, no step numbers of the work log, no names of internal functions.
- No line about an AI agent, and no mention of other engines the ideas came from (`AGENTS_LOCAL.md`).
- `.md` files take no license header.

## 3. Pictures

Notes without pictures are not finished. The best and most interesting changes come first, each with its picture right under it; requirements, the install and the lists go below them.

- **Order by what a visitor would stop at**: what changes the picture on screen first (light, reflections, the image), then what changes how the game feels or is used, then the rest. Open with one picture, before any list.
- **Fresh frames of the build that is released**, not the sheets of old pull requests: those have debug captions, 640-pixel panels, and show states the release no longer has. Take both runs at 1920x1080 (`_smoke` first: the window is moved in the first seconds):

  ```
  tools\vdemo\run-vdemos.ps1 -OutDir build\vdemo\release-shots\on  -Demos _smoke,<demos> -ExtraArgs '+set','r_windowWidth','1920','+set','r_windowHeight','1080'
  tools\vdemo\run-vdemos.ps1 -NoDeploy -OutDir build\vdemo\release-shots\off -Demos _smoke,<demos> -ExtraArgs '+set','r_windowWidth','1920','+set','r_windowHeight','1080','+set','<the feature's cvar>','0'
  ```

  The build has to be the commit that is released. One game at a time; about 3 minutes and 3 GB per run of ten demos.
- **Choose by eye.** `python .claude\skills\release-notes\pairs.py build\vdemo\release-shots <out> check <name>:<demo>:<tic> ...` puts candidate pairs on one sheet; look at it and keep the frames where the change is plain at a glance. A pair whose halves look alike at thumbnail size is dropped, however correct it is. `... final ...` writes `<name>-off-on.png` (both halves, captioned) and `<name>.png` (the frame alone); name them `v<tag>-...`.
  - The lab rooms (`27`-`30`, `31`) show a feature best; add one or two retail maps so that it is the game too.
  - What has no on/off (a menu, the console, the editor) is a crop of a frame from `research/video/screenshots/<step>_*/`. Look at it first: no user name, path or unmerged feature in it.
- **Upload** with `gh image --repo ovr/doom-3-raymaster <files>` and paste the URLs; never commit a picture. Keep the files in `research/video/screenshots/release_<tag>/`.
- A new upload answers 404 without a login until a published release, issue or pull request holds it. After publishing, open the release logged out and check every picture; some pictures of #13 and #15 never became public.
- A caption says what to look at, in one sentence. A number stays in a table, not in a picture.
- Delete `build\vdemo\release-shots` when the release is out.

## 4. Check

- Every pull request of `prs.txt` was read and its player-facing change is in the notes or left out on purpose; nothing of `open-prs.txt` is anywhere.
- No license text, no `#N`, no commit or pull request counts: `grep -n -i -E "#[0-9]+|licen|commits|pull request" docs/releases/<tag>.md` finds nothing.
- `git diff --check` on the file; links have the right tag.
- Tell the user what you were not sure of (an issue that may be fixed, a claim taken from one pull request only), in the chat, not in the notes.

## 5. Commit and publish

- Commit `docs/releases/<tag>.md` on a branch as the repository's rules say (`docs: the release notes of <tag>`). Do not push.
- **Publishing is outward-facing: only on the user's explicit word for this tag.** The file has to be on `origin/master` first, so that the tag holds it.
- Then, with `<sha>` the commit of `origin/master` to release:

  ```
  gh release create <tag> --repo ovr/doom-3-raymaster --target <sha> --title "<tag>" --notes-file docs/releases/<tag>.md
  ```

  This makes the tag. The tag starts `.github/workflows/release.yml`, which builds Release, runs the tests and uploads both archives into the release that is already there. Do not make it a draft: a draft makes no tag, so nothing is built.
- If the tag was pushed first, the workflow has made the release with GitHub's generated notes. Replace them:
  `gh release edit <tag> --repo ovr/doom-3-raymaster --notes-file docs/releases/<tag>.md`
- Watch the run (`gh run list --repo ovr/doom-3-raymaster --workflow release.yml --limit 1`) and report whether both archives are on the release.
