# Zoominator: notes for Claude

OBS Studio plugin (C++17, Qt6, libobs) that records attractive vertical Reels: zoom, 3D tilt, click halo,
focus spotlight, frame, camera ring, titles, outro and subtitles. Canvas is usually 1080x1920 (also 1920x1080). Read `ARCHITECTURE.md`
first for threads, files and where things go.

## Working with the owner

- The owner speaks Persian and is a programmer. Reply in Persian; keep code, commit messages and PR text in English.
- Explain first when he asks "why" or "tell me first", and build only after he agrees.
- Say plainly that a change is untested in real OBS unless he reports he tested it. Never claim a visual result
  you have not seen.
- Windows only for him. He records videos of the output; analyzing his mp4 (ffmpeg + numpy, frame by frame) is the
  best way to diagnose visual bugs.

## Design

- Everything that is drawn is flat: solid colors, clean shapes, plain type. This covers overlays, transitions, the
  outro, titles, dialog controls and buttons, and previews shown to him.
- Nothing that looks AI-generated: no glassmorphism, frosted or blurred panels, neon or glow, gradients, drifting
  colored lights or heavy rounded pill buttons.
- Sound effects follow the same rule: short, dry, natural sounds (a soft whoosh, a muted thud). No dings, chimes,
  bells, sparkles or synthetic ringing tones. He judges them by ear: send him the file to listen to.
- One exception, asked for by him: the webcam window (`cam-stage-source`) has a liquid glass look with a colored rim and
  glow. It does not change the rule for anything else.
- When a design copies a known app (the outro is Instagram Direct), follow that app's own flat look.

## Workflow

- Work on a branch from `origin/main`, never on `main`. One small change per PR; refactors must not change behavior.
- Build: opening a PR runs the format checks and the Windows build by itself (about 9 minutes); wait for them before
  telling him to merge. MSVC treats warnings as errors, and the build is the only Windows compile check. Without a PR,
  run `gh workflow run Dispatch --ref <branch> -f job=build`. If a run fails before any step starts, it is a
  billing/quota problem on the GitHub account, not the code.
- Before a new branch, `git fetch origin main` and branch from `FETCH_HEAD` (a plain `git fetch origin` may not move
  `origin/main` in a cloud checkout).
- Open the PR with the REST API (`gh api repos/alimnejad27-cmyk/dev-zoom/pulls ...`); GraphQL (`gh pr create`) is
  blocked. Then tell him which PR to merge.
- After merging he runs Dispatch on `main` and copies the `zoominator` folder (DLL plus `data`) from the artifact into
  `C:\ProgramData\obs-studio\plugins\` (hidden folder; the OBS 33 layout). His OBS itself is installed (not portable)
  on `E:\obs-studio`, which does not matter for this path. Confirmed on OBS 33.0.0: no Legacy tag. The old
  `obs-plugins\64bit` + `data\obs-plugins` layout inside the OBS folder is Legacy in OBS 33 and stops loading in OBS 34.
  He knows this: after a finished change just say which PR to merge. Do not repeat the Dispatch/copy steps, and do not
  say whether `data` is needed. Mention only something unusual (for example a log line he must send back).
- The repo is `alimnejad27-cmyk/dev-zoom` (formerly `port-dev`; imported from `AliCT27/zoom-obs`, without its
  history). A new session may need `add_repo` with `access: push` before `gh api` works. A session attached under the
  old name must keep using `port-dev` in `gh api` paths.
- The original project (upstream) is https://github.com/mmlTools/zoominator: this plugin is developed from it and
  customized for the owner.
- Never push to or open PRs against that upstream repo. Only this repo. No tokens or secrets in chat or
  files; the repo is public.
- A stop-hook may warn about "unpushed commits" right after a push; check `git ls-remote origin <branch>` first.

## Testing on Linux

There is no Windows here, but much can be checked before he tries it:

- Dialog behaviour: build `src/*.cpp` (without `plugin-main.cpp`) into a small test program with the OBS calls
  stubbed, run it under Xvfb, drive real mouse input with `xdotool` and grab the window.
- Shader output: `obs_reset_video` with `libobs-opengl` under Xvfb, render the source into a texrender and save it
  as a PNG. Show him the picture and say it is a render, not OBS.

## Code rules that matter

- Never change the scene graph from the graphics thread (`videoTick`). Publish a `pending*` value; the main thread
  (`onTick`) applies it.
- Simple settings (a switch or a number) go in the table at the top of `zoominator-settings.cpp`; settings with
  special rules are written by hand in `loadSettings`/`saveSettings`. Every new setting also needs its dialog
  control and both locale files (`en-US.ini`, `fa-IR.ini`).
  English texts use American spelling ("color", "center").
- Shader math (`data/*.effect`) must match its CPU twin (for example the focus beam profile in `beamExponent`).
- Shaders are compiled only when OBS loads them, so the Windows build cannot catch a shader error and a broken one
  silently removes the feature. After editing a `.effect`, strip the `technique` block, make the uniforms plain
  globals and run `glslangValidator -D -e <PixelShaderName> -S frag -V file.hlsl -o /dev/null` (apt: glslang-tools).
  Also assert that every text replacement in a patch script actually matched.
- Halo size and position are read from the scene item's own transform, not from values published by another thread
  (that caused one-frame glitches).
- Per-platform code stays behind `#ifdef` inside `zoominator-screen.cpp` and `zoominator-input.cpp`.
