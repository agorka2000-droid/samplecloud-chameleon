# SampleCloud Chameleon

A plugin that turns into the synth a preset is for. Pick a preset from the
[sample.cloud](https://sample.cloud) catalog, and Chameleon loads that synth from the plugins
installed on your computer, applies the preset, and saves both with your project. The browser
shows only presets for synths you actually have.

It is the modern version of iChameleon, a VST2 shell from the 2000s that did the same with a local
preset library.

Status: **milestone 1, Windows only**. It is a CLAP instrument and, through
[clap-wrapper](https://github.com/free-audio/clap-wrapper), a VST3 instrument. It hosts CLAP and
VST3 synths. It was tested with Surge XT 1.3.4 and Odin 2 2.4.1, in both formats.

## How it works

```
 DAW ──► Chameleon (CLAP / VST3) ──► hosted synth (CLAP or VST3, in process)
            │  top bar: synth ▾  ◀ ▶ preset   [Upload] [Presets] [Synth] [Settings]
            │  Presets: synths you have × categories × search  (GET /v1/assets?kind=preset&plugin=…)
            │  Synth:   the hosted synth's own editor, in a child window under the bar
            │  Upload:  the synth's current sound to your sample.cloud profile (POST /v1/me/presets/uploads)
            └─ project state: which synth, which preset, the synth's own state
```

- **Finding plugins.** A background thread walks the standard CLAP and VST3 folders, `CLAP_PATH`,
  and any folders you add in Settings. Each new or changed module is scanned in a **child process**:
  `rundll32` runs `SccScanW`, an export of Chameleon's own DLL. A plugin that crashes or hangs
  while loading only takes the scanner down, and it goes on the block list ("Retry blocked plugins"
  scans it again). Results are cached in `%LOCALAPPDATA%\sample.cloud\chameleon\plugins.json`, keyed
  by path, size and modification time.
- **Matching.** `GET /v1/plugin-products` lists the synths the catalog has presets for, with their
  plugin ids (CLAP ids, VST3 class ids as 32 hex digits). The match runs **on your computer**, so
  your list of plugins never leaves it. A product that lists no ids for a format falls back to its
  name. With a server that predates the endpoint, Chameleon uses a built-in list (Surge XT, Odin 2).
  It also searches one synth at a time there, because such a server does not take a list in
  `plugin=`.
- **Applying a preset.** A click gets the preset into your sample.cloud library, downloads it, and,
  if needed, loads the synth it is for (CLAP preferred, see Settings). Then it is applied by the
  first route that fits:
  1. CLAP `preset-load` with the file (Surge XT, Six Sines);
  2. `.vstpreset` through the VST3 SDK's `PresetFile`;
  3. converted to the plugin's state: a VST2 `.fxp` / `.fxb` opaque chunk goes in as is (Surge XT
     VST3), except an OB-Xf program, which is put inside the `<program>` element its state has; a
     JUCE ValueTree preset (`.odin`) or a JUCE XML program (Monique's `.mlprog`) is turned into the
     XML state block JUCE plugins load; a Firefly Synth 2 patch (`.ff2preset`, zlib-packed JSON)
     gets the theme and GUI fields its state loader wants; anything else goes in as raw bytes (Six
     Sines VST3 takes its `.sxsnp` as state).
- **Audio.** The synth runs in process. Notes, MIDI and the transport go through as MIDI 1.0 events,
  and the synth's stereo output is Chameleon's output. The synth is swapped on the main thread
  under a mutex that the audio thread only try-locks: a swap costs one silent block, never a wait.
  Chameleon reports the synth's latency (and asks for a restart when it changes).
- **Parameters and automation.** A DAW reads a plugin's parameter list once (VST3 fixes it when the
  plugin loads), but the synth inside Chameleon changes. So Chameleon always shows 256 parameters,
  "slots", and maps each one to a parameter of the hosted synth:
  - When a synth loads, its first 128 automatable parameters take slots 1–128; the rest show as
    "Unassigned N".
  - Touching a knob in the synth's editor that has no slot yet gives it the first free one, and
    the status line says which. The DAW hears that first touch too, so a DAW that learns
    parameters from edits (Live's Configure, "last touched" in others) picks the knob up at once.
  - When the synth or a preset changes, only the slot names and values change: CLAP `rescan`
    with INFO and VALUES, VST3 `kParamTitlesChanged` through clap-wrapper.
  - Automation from the DAW goes to the synth at the sample it is set for, and the synth's editor
    follows it.
  - Knobs turned in the synth's editor go back to the DAW as edits with gestures, so the DAW can
    record them.
  - The slot mapping is saved with the project, so automation keeps reaching the same synth
    parameter.
- **Project state** (`chameleon_state.h`): `"SCCH"`, version, JSON
  `{plugin: {format, id, name, vendor, version, path}, preset: {asset_id, title, product, path}, params: [synth parameter id per slot, -1 for a free slot]}`,
  then the synth's own state. When a project names a synth that is not installed (or does not
  load), Chameleon stays silent, says so in the bar, and **saves that state back unchanged**, so
  the project is not lost on a machine without the synth.
- **Uploading a preset.** Upload saves the hosted synth's current sound as a preset file: a
  `.vstpreset` for a VST3 synth, and for a CLAP synth a `.clap-preset`, the state as the synth saved
  it (CLAP has no preset file of its own; Chameleon applies one as state, never through
  `preset-load`). A second instance of the synth applies that file, which proves it brings the
  sound back, and plays the catalog's preview phrase on a thread of its own (the category picks the
  phrase and note; 48 kHz float WAV). The form asks for a title, category, tags, description,
  license, and whether to publish now; the preset is private until published. The author credit
  is asked once and saved to the account; after that it is shown read-only, with a button to the
  account page where it changes. sample.cloud checks the file, levels the preview and makes the
  preset (SampleCloud `docs/user-presets.md`). Uploads need the `presets:write` scope: Chameleon
  asks for it when it signs in (and signs in without it on a server that does not offer it), and a
  sign-in from before asks the user to sign in again.
- **Account.** Chameleon signs in with SampleCloud Player's OAuth client and uses the same credential
  store, so signing in to one signs in to both. Downloads go to the same library.

## Download

Windows x64 builds are on the [Releases](https://github.com/agorka2000-droid/samplecloud-chameleon/releases)
page: a zip with `SampleCloud Chameleon.clap`, `SampleCloud Chameleon.vst3` and the license texts.
Copy the `.clap` to `%LOCALAPPDATA%\Programs\Common\CLAP` and the `.vst3` folder to
`C:\Program Files\Common Files\VST3`. The builds are not code-signed. A tag `v<version>` builds and
publishes them (`.github/workflows/release.yml`).

## Building

Windows, Visual Studio 2022, CMake 3.21+. The dependencies are fetched at configure time: the VST3
SDK 3.8.0 (MIT), clap-wrapper 0.18.0, Dear ImGui 1.91.9b, samplecloud-cpp and nlohmann/json.

```powershell
cmake -S . -B build
cmake --build build --config Release --target SampleCloudChameleon_clap SampleCloudChameleon_vst3 scc-test-host
```

The plugins end up in `build/plugins/CLAP/Release/SampleCloud Chameleon.clap` and
`build/plugins/VST3/SampleCloud Chameleon.vst3`. Copy them to your CLAP / VST3 folder, for example
`%LOCALAPPDATA%\Programs\Common\CLAP` or `C:\Program Files\Common Files\VST3`.

## Testing without a DAW

`scc-test-host` is a small CLAP host. It loads the `.clap`, gives it a project state, plays a chord
into a WAV, and saves the state again:

```powershell
# a synth and a preset file, then save the project state
build\Release\scc-test-host.exe "build\plugins\CLAP\Release\SampleCloud Chameleon.clap" --plugin clap org.surge-synth-team.surge-xt "$env:LOCALAPPDATA\Programs\Common\CLAP\Surge XT.clap" --preset "$env:LOCALAPPDATA\Programs\Common\SurgeXTData\patches_factory\Basses\Attacky.fxp" --out surge.wav --save surge.state
# open the project again
build\Release\scc-test-host.exe "build\plugins\CLAP\Release\SampleCloud Chameleon.clap" --load surge.state --out restored.wav
# the editor for 10 s, with a picture of the whole window
build\Release\scc-test-host.exe "build\plugins\CLAP\Release\SampleCloud Chameleon.clap" --load surge.state --gui 10 --window-shot window.bmp
```

`--params` lists the slots. `--set-param <slot> <0..1>` sends one slot a value with the first notes,
then reads it back through the synth after the render.

`ctest -C Release` in `build` runs these with Surge XT and Odin 2 when they are installed.

Other tools:

- `scc-scan <clap|vst3> <module>` lists a module's plugin classes as JSON (what the scanner does).
- `scc-render <clap|vst3> <module> [--preset f] [--save-state f] [--load-state f] [--save-preset f]`
  hosts any synth directly and renders a WAV. `--save-preset` writes the file Upload would send. With `--phrase arp-chord|chord|bass|hits --root N` it plays
  sample.cloud's preview phrase instead and prints the result as JSON; SampleCloud renders the Odin 2
  previews of its catalog this way.

Development switches: `SCC_EDITOR_VIEW=plugin` opens the synth's editor, and
`SCC_EDITOR_PAGE=settings` opens the settings page. `SCC_EDITOR_SCREENSHOT=file.bmp` saves an
ImGui frame (`SCC_EDITOR_SCREENSHOT_FRAME` picks which one). `SCC_EDITOR_SYNTH=<slug>` picks a synth
in the sidebar (`odin-2`), and `SCC_EDITOR_GET=n` gets the n-th search result. `SAMPLECLOUD_API`
points the plugin at a development server.

## Layout

| Path | What |
| --- | --- |
| `src/host/` | hosting: `HostedPlugin` and its CLAP and VST3 implementations, preset file routes (`fxp`, `juce_state`, `preset_files`) |
| `src/chameleon_plugin.*` | the CLAP plugin: audio, swapping the hosted synth, state, GUI size |
| `src/plugin_registry.*`, `src/scan_process.*` | finding installed plugins, the out-of-process scan |
| `src/product_match.*` | installed plugins ↔ sample.cloud plugin products |
| `src/cloud_session.*` | sign-in, plugin products, preset search, downloads and uploads (background threads) |
| `src/preview_job.*`, `src/host/preview_render.*` | the preview of an uploaded preset: a second synth instance plays the catalog's phrase |
| `src/editor_ui.*`, `src/win32/` | the ImGui editor and its Win32 / Direct3D 11 window |
| `tools/` | `scc-test-host`, `scc-scan`, `scc-render` |

## Known limits (milestone 1)

- Windows only. The hosting code has macOS / Linux branches, but they were never built, and the
  editor window and the scanner's child process exist for Windows only. AU hosting comes later.
- Hosted synths run in Chameleon's process. The scan is protected; loading a synth that crashes
  takes the DAW down, as it would without Chameleon.
- Slots are continuous 0–1 parameters with a default of 0: a DAW cannot know a synth's steps or
  defaults when it reads the list. The text shown for a value is the synth's own.
- One stereo output, no audio input (instruments only); effects are listed but not offered.
- An uploaded `.clap-preset` applies only to the CLAP build of its synth, and a `.vstpreset` only to
  the VST3 build: Chameleon loads that build for it, whatever Settings prefer, and says the synth
  is not installed when only the other build is.
- The catalog has the factory presets of Surge XT, Odin 2, Six Sines, Monique, OB-Xf and Firefly
  Synth 2, with audio
  previews. Other synths are matched by their ids but have no presets in the catalog yet.

## License

MIT (see `LICENSE`). The third-party code it is built from, and its licenses, are listed in
`THIRD_PARTY_NOTICES.md`. The names and logos are not covered by the MIT license; see
`TRADEMARKS.md` before you ship a modified build. Presets come from sample.cloud under their own
licenses. Each preset's page names its author and license.
