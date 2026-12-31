# SampleCloud Chameleon

A plugin that turns into the synth a preset is for. Pick a preset from the
[sample.cloud](https://sample.cloud) catalog, and Chameleon loads that synth from the plugins
installed on your computer, applies the preset, and saves both with your project. The browser
shows only presets for synths you actually have.

It is the modern version of iChameleon, a VST2 shell from the 2000s that did the same with a local
preset library.

Status: **milestone 1, Windows and macOS**. It is a CLAP instrument and, through
[clap-wrapper](https://github.com/free-audio/clap-wrapper), a VST3 instrument, an Audio Unit (macOS)
and a standalone app with its own audio and MIDI settings. It hosts CLAP and VST3 synths. It was
tested with Surge XT 1.3.4 and Odin 2 2.4.1, in both formats, on Windows.

## How it works

```
 DAW ──► Chameleon (CLAP / VST3) ──► hosted synth (CLAP or VST3, in process)
            │  top bar: synth ▾  ◀ ▶ preset   [Play] [Upload] [Presets] [Patterns] [Synth] [Settings]
            │  Presets: synths you have × categories × search  (GET /v1/assets?kind=preset&plugin=…)
            │  Patterns: MIDI loops that play through the synth, to drag into the DAW (GET /v1/patterns)
            │  Synth:   the hosted synth's own editor, in a child window under the bar
            │  Upload:  the synth's current sound to your sample.cloud profile (POST /v1/me/presets/uploads)
            └─ project state: which synth, which preset, the synth's own state
```

- **Finding plugins.** A background thread walks the standard CLAP and VST3 folders, `CLAP_PATH`,
  and any folders you add in Settings > Plugin folders. Each new or changed module is scanned in a
  **child process**: `rundll32` runs `SccScanW`, an export of Chameleon's own DLL. A plugin that
  crashes or hangs while loading only takes the scanner down, and it goes on the block list ("Retry
  blocked" in Settings > Plugins scans it again; that page lists everything found). Results are
  cached in `%LOCALAPPDATA%\sample.cloud\chameleon\plugins.json`, keyed by path, size and
  modification time.
- **Matching.** `GET /v1/plugin-products` lists the synths the catalog has presets for, with their
  plugin ids (CLAP ids, VST3 class ids as 32 hex digits). The match runs **on your computer**, so
  your list of plugins never leaves it. A product that lists no ids for a format falls back to its
  name. With a server that predates the endpoint, Chameleon uses a built-in list (Surge XT, Odin 2).
  It also searches one synth at a time there, because such a server does not take a list in
  `plugin=`.
- **Get synths.** A page of the synths the catalog has presets for (from the list of synths, the synth
  menu, or the browser when none is installed). For free ones sample.cloud lists the author's own release files
  with their SHA-256 (`installs` in `GET /v1/plugin-products`); Chameleon downloads them from GitHub,
  refuses a file that differs, and puts the CLAP and VST3 into the user's own plug-in folders
  (`%LOCALAPPDATA%\Programs\Common`, `~/Library/Audio/Plug-Ins`), so no administrator is needed. A plug-in that is
  there already is never replaced. Where the author has only an installer (an .exe, or a disk image on macOS),
  Chameleon checks it and opens it as a double click would, never silently and marked as a download, so the system
  asks what it always asks; it finds the synth once the user has finished. The other synths have
  a link to their sites. `synth_build.cpp` reads the list and places the files, `synth_installer.cpp` does the rest.
- **Patterns.** The MIDI patterns of [sample.cloud/midi](https://sample.cloud/midi) by role, genre, scale, length,
  voices, timing and the controllers they move. A click loops one through the loaded synth, and it goes on while you
  step through presets or synths; Play in the top bar stops and starts it from every page. It plays at the DAW's
  tempo, and in time with its song while that runs, or at its own tempo or one you set; in its key or another; a
  rolled chord as fast as you like. Drag a row, or the pattern under the list, onto a track: a `.mid` of exactly its
  bars, in that key and tempo (written to `%LOCALAPPDATA%\sample.cloud\chameleon\patterns`; macOS:
  `~/Library/Application Support/sample.cloud/chameleon/patterns`). The picked pattern is saved with the project.
  Stopping it, another preset or closing the window lets go of each of its notes and puts the controllers it moved
  back to rest, or to where your own wheel or pedal is; the keyboard plays along untouched. `pattern.cpp` has the
  rules, the same as sample.cloud's, and `pattern_player.cpp` the loop. The user's own patterns
  (`GET /v1/me/patterns`) have the same filters; from a server without that address they come with the upload config,
  as notes and tempo only. Both lists say which genres have patterns (`genres`); an older server's library is looked
  through for them.
- **Sorting.** A click on a column's header sorts the list by it, a second click turns the order around
  and a third takes the sort off. The server sorts (`sort=plugin`, `preset_category`, `preset_author` or
  `title`, with `order=desc`), because the list comes in pages. Within a category or an author the
  presets stay grouped by synth, so going down the list reloads the synth as rarely as possible.
- **Filters.** A preset's right-click menu filters the list by its author or its category, and by
  any of its tags; a second click on a checked item takes that filter off. The strip under the list
  shows the preset's tags as chips, and a click on one filters by it. The filters in use show as
  chips at the top of the sidebar, where a click takes one off. They go to the server with the
  search (`preset_author`, `preset_category`, `tag`, all of them at once), so the counts per synth
  and per category count only what passes them; each list's counts leave out its own pick, so the
  other synths keep theirs. The SYNTHS heading folds that list (`synths_folded` in chameleon.ini). A server from before `preset_author` ignores it.
  Beside the categories the sidebar lists the tags of the presets found, the most used first (the
  `tag` facet; from an older server, the tags of the presets loaded so far, without counts).
  The tags of the preset under the mouse light up there.
- **Tags left out.** Alt+click (Option on a Mac) or a right-click on a tag leaves out the presets that
  have it (`exclude_tag`), in the tag list and on the chips under the presets; on a chip among the
  filters it turns the filter around. A tag left out is struck through in both places, and a click
  brings its presets back.
- **Your own tags.** "+ Tag" in the strip under the list, or "Your tags..." in a preset's menu, opens the
  tags the user gives a preset for themselves: any words; the last ones used are offered first,
  then polyphonic and monophonic (one replaces the other), then every common tag of the catalog, narrowed
  down as one types, so that nobody makes up another word for one of them. Only
  they see them (outlined on the chips), and the tag list and filters know them like the public ones
  (`GET /v1/me/tags`, `PATCH /v1/me/tags/asset/{id}`, `my_tags=true` in a search). When many people give a preset
  the same tag, sample.cloud may make it public; then it cannot be taken off here. Without that
  endpoint on the server there is no button.
- **The filters stay.** The search, the filters and the sort outlive the window and are saved with the
  project (`browser` in the state).
- **No start sound.** A synth that loads for a preset stays silent until the preset is in it, and a
  tenth of a second more, since some synths take it on their audio thread.
- **Likes, dislikes and hearts.** Only the loaded preset can be rated: the strip under the list
  shows a like, a dislike and a heart for it while it is about that preset, so a vote comes from
  someone who heard the sound. They are the site's ratings and favorites (`PUT /v1/me/ratings/asset/{id}`
  with `vote`, `PUT` / `DELETE /v1/me/favorites/asset/{id}`): a like counts in "Most liked" on
  sample.cloud, and a heart keeps the preset in the user's favorites there. The list shows the user's
  own marks in each row; the heart next to the search box lists only the hearted presets (fetched
  one by one and filtered on the computer, since `/v1/assets` has no favorites filter). The marks
  load once after sign-in (`GET /v1/me/favorites`, `GET /v1/me/ratings`). Voting needs a confirmed
  email address on sample.cloud; a refused vote is undone and the status line says why.
- **Level meter.** The "Chameleon" title in the bar is the output meter. In silence it is the plain
  light title; with sound its letters go dark and fill from left to right with the peak level (-48
  to 0 dBFS; the upper half of the letters is the left channel, the lower half the right): green,
  yellow from -9 dB, red from -3 dB, and a bright sliver marks the peak hold. When a sample goes
  over full scale the whole word turns red for a moment; a click resets it. The audio thread only
  keeps the peaks since the editor's last frame (atomics); the editor applies the release.
  `SCC_EDITOR_METER=<linear peak>` fixes the level and `SCC_EDITOR_QUERY` fills the search box, for
  screenshots.
- **Applying a preset.** A click gets the preset into your sample.cloud library, downloads it, and,
  if needed, loads the synth it is for (CLAP preferred, see Settings). Then it is applied by the
  first route that fits:
  1. CLAP `preset-load` with the file (Surge XT, Six Sines, JC303's `.json`);
  2. `.vstpreset` through the VST3 SDK's `PresetFile` (in a CLAP build: the synth's own state in it,
     see Known limits);
  3. converted to the plugin's state: a VST2 `.fxp` / `.fxb` opaque chunk goes in as is (Surge XT
     VST3), except an OB-Xf program, which is put inside the `<program>` element its state has; a
     JUCE ValueTree preset (`.odin`) or a JUCE XML program (Monique's `.mlprog`, RipplerX's `.xml`) is turned into the
     XML state block JUCE plugins load; a Firefly Synth 2 patch (`.ff2preset`, zlib-packed JSON)
     gets the theme and GUI fields its state loader wants; anything else goes in as raw bytes (Six
     Sines VST3 takes its `.sxsnp` as state). A VST3 build gets the state inside the layers its own
     state has (a `.clap-preset` included).
- **Audio.** The synth runs in process. Notes, MIDI and the transport go through as MIDI 1.0 events,
  and the synth's stereo output is Chameleon's output. The synth is swapped on the main thread
  under a mutex that the audio thread only try-locks: a swap costs one silent block, never a wait.
  Chameleon reports the synth's latency (and asks for a restart when it changes).
- **Transport.** The synth gets the DAW's place in beats, seconds and samples with the tempo, the bar
  and the time signature; a timeline the DAW leaves out follows from the other. Some arpeggiators
  stay silent without one of them (Mono/Fury without seconds). Offline renders play at 120 BPM.
- **Parameters and automation.** A DAW reads a plugin's parameter list once (VST3 fixes it when the
  plugin loads), but the synth inside Chameleon changes. So Chameleon always shows 256 parameters,
  "slots", and maps each one to a parameter of the hosted synth:
  - When a synth loads, its first 128 automatable parameters take slots 1–128; the rest show as
    "Unassigned N".
  - Touching a knob in the synth's editor that has no slot yet gives it the first free one, and
    the status line says which. The DAW hears that first touch too, so a DAW that learns
    parameters from edits (Live's Configure, "last touched" in others) picks the knob up at once.
    Only the user's touch counts: the synth's editor is in view, no preset was loaded in the last
    second, and a knob or two move at a time. Some synths send a gesture for every parameter of a
    preset they load.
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
  `preset-load`). Another instance of the synth applies that file, which proves it brings the
  sound back, and plays the catalog's preview phrase on a thread of its own (the category picks the
  phrase and note; float WAV), then whatever else the server asks for in the upload-config's
  `renders` (one long note at C3, a chord that ends with it, the same note again) and `tempo_renders`
  (that note at another tempo): from them sample.cloud tells mono from poly and what follows the
  tempo, whatever the preview plays. Each is played
  from a fresh instance, as the server renders them. The notes of each phrase come from the server
  too (the upload-config's `phrases`), so a phrase changes or a new one comes without a Chameleon
  release; Chameleon's own copy plays only when the server sent none (an older server). Renders
  with a phrase neither sent nor known are skipped; without `renders` it makes the preview only. The
  form's **Preview** row can put a note sequence in the place of the phrase: one the user wrote on
  sample.cloud or a built-in one (the upload-config's `sequences`, `metadata.sequence` in the request),
  rendered at its own tempo; one that leaves no second for the release within the longest preview is
  shown but cannot be picked. **Listen** plays the same notes into the hosted synth (`src/audition.*`),
  with the transport the render gives it, so it needs a DAW that runs the plugin. All of them go up
  with the preset (`preview`, plus `renders` in `POST /v1/me/presets/uploads`; `src/upload_plan.cpp`). The form asks for a title, category, tags, description,
  license, and whether to publish now; the preset is private until published. It starts from what
  the synth's own state says about the patch (`src/patch_info.*`): the name picked in the synth's
  editor (Vital's `preset_name`, Surge XT's `<meta name>`, a `presetName`-style attribute), else the
  preset Chameleon applied; the category from the synth's word or the preset file's folder; the
  synth's comment as the description; and a note when the synth names another author. The author credit
  is asked once and saved to the account; after that it is shown read-only, with a button to the
  account page where it changes. sample.cloud checks the file, levels the preview and makes the
  preset (SampleCloud `docs/user-presets.md`). When the sound came from a preset the user uploaded
  (loaded from sample.cloud, or uploaded from here), the form starts as an update of it, with
  **Update** and **Upload as new** at the top: an update sends `asset_id` and `base_revision`, and the
  page, likes, license and visibility stay. It is offered only when the upload-config says `updates`,
  the format matches and the synth does not name another patch by now. A preset of the user's own is
  deleted from its right-click menu on the Presets page. Uploads need the `presets:write` scope: Chameleon
  asks for it when it signs in (and signs in without it on a server that does not offer it), and a
  sign-in from before asks the user to sign in again.
- **Account.** Chameleon signs in with SampleCloud Player's OAuth client and uses the same credential
  store, so signing in to one signs in to both. Downloads go to the same library.

## AI assistants (MCP)

Chameleon can let an AI assistant on your computer design sounds on the hosted synth. It runs a
[Model Context Protocol](https://modelcontextprotocol.io) server (Streamable HTTP, JSON responses)
that an MCP client such as Claude Code connects to. The assistant cannot listen, so Chameleon
renders notes for it and describes the sound in numbers and pictures.

Turn it on in **Settings → AI assistants (MCP)**. The server listens on `127.0.0.1` only (port
8767 by default), every request needs the bearer token shown there, and requests whose `Host` or
`Origin` is not this computer are refused. **Copy the Claude Code command** puts this on the
clipboard:

```powershell
claude mcp add --transport http chameleon http://127.0.0.1:8767/mcp --header "Authorization: Bearer <token>"
```

Codex has no command-line flag for a fixed header, so **Copy the Codex config** copies a table for
`%USERPROFILE%\.codex\config.toml` (`~/.codex/config.toml` on a Mac), which the ChatGPT desktop app,
the Codex CLI and the IDE extension share. Paste it at the end of the file and restart them:

```toml
[mcp_servers.chameleon]
url = "http://127.0.0.1:8767/mcp"
http_headers = { "Authorization" = "Bearer <token>" }
```

The server takes its port for itself (`SO_EXCLUSIVEADDRUSE` on Windows, no `SO_REUSEPORT` on a
Mac). With the shared port httplib asks for by default, another program listening on the same port
(Python's `http.server`, say) could answer the clients instead; now Chameleon reports the port as
taken, and another port in the settings fixes it.

One server serves every Chameleon instance in the DAW; tools take an optional `instance` number
(`get_status` lists them; the default is the only one, the one whose editor is open, or the newest).

| Tool | What it does |
| --- | --- |
| `get_status` | instances, the synth each hosts, its preset, parameter count, snapshots; the Upload page's form as it stands (`upload_form`) and how the last upload went (`upload`), so an assistant never needs the window to check them |
| `list_synths`, `load_synth` | installed synths; load one into an instance |
| `list_cloud_synths` | the synths sample.cloud has presets for: how many, whether each is installed here (CLAP, VST3), which one the instance hosts |
| `search_cloud_presets` | the preset search of the Presets page: for the hosted synth by default, or the installed ones, all, or one by slug or name; `query`, `category`, paged with `cursor`; ids, synth, category, author, tags, license, page, and counts per category |
| `load_cloud_preset` | gets a preset by id as a click on the Presets page does (into the user's library, downloaded, applied), loading its synth first when another is hosted; needs the user signed in, and terms they have not accepted wait for them in the window |
| `list_my_cloud_presets` | the user's own uploads to sample.cloud (published and private) with their category and tags, and the categories a preset may have |
| `set_cloud_preset_tags` | sets the title, the description, the category and the tags (`tags` replaces them, `add_tags` / `remove_tags` change them) of one of the user's uploads; needs the upload sign-in (presets:write) |
| `upload_preset` | uploads the current sound as the Upload page does: the preset file, a preview with the category's phrase and the other renders sample.cloud asks for; public unless `public: false`. `title`, `description` and `category` default to what the synth says about the patch; `rights: true` (the user confirmed it is theirs to share) is required, and `author` for a user with no credit yet. Waits up to ~100 s for sample.cloud's check; `status: true` tells how the last upload ended. With `id` the sound replaces the one of that preset of the user's: page, likes, license and visibility stay, and so do title, description, category and tags unless given; refused if the preset changed on sample.cloud since it was loaded, unless `overwrite: true` |
| `fill_upload_form` | writes the same fields (`title`, `category`, `tags`, `description`, `license`, `public`, `author`) into the Upload page of Chameleon's window and opens it, checked against sample.cloud's categories and licenses; the user confirms the rights and clicks Upload. The form starts with empty tags for each sound, and is saved with the project |
| `list_parameters` | the synth's parameters with values and display text, filtered by `query`, `changed_only`, paged |
| `set_parameters` | set by id or name, as a value (CLAP: the parameter's range, VST3: 0..1) or a text the synth parses; returns what the synth now has |
| `render` | plays notes (or a preview phrase, with the notes sample.cloud plays it with: `GET /v1/phrases`, fetched at most every 10 minutes, Chameleon's own copy when out of reach) on a second instance of the synth with the current sound, reset before each render, and returns a `render_id`, an analysis, a spectrogram and a spectrum (PNG), and the WAV (a path and an MCP resource). For this render only, the synth keeping its sound: a snapshot, a library preset (`preset`), assets, `bypass` groups from the profile (effects, one effect, an oscillator, Vital's random phase), `state_values`, parameter `overrides`, a `fresh_instance`; `compare_to` an earlier render |
| `render_batch` | up to 16 such variations with the same notes, as a table; `baseline` compares each to one of them |
| `read_render` | a render's samples as an embedded `audio/wav` resource, not normalized (32-bit float or 16-bit, stereo or mono, a time window); the renders are also MCP resources `chameleon://renders/<id>.wav` (the newest 64) |
| `compare_renders` | how two renders differ: in samples (phase counts) and in magnitude spectra over time (phase does not), with the analysis numbers side by side |
| `listen` | what a render sounds like to sample.cloud's CLAP model (`POST /v1/audio/analyze`, `src/mcp/listen.*`): the instruments, genres, moods and attributes the 20 nearest catalog sounds vote for (hints, not a verdict) and the most similar sounds and presets with their similarity and page. A `render_id`, or the current sound rendered first. Each catalog preset has two CLAP vectors, its preview phrase and one long note. Without `render_id`, `notes` or `phrase` listen renders phrase `note` at C3 and searches the presets' notes (`compare: note`, presets only): the timbre alone, on equal terms (`render` keeps its single C3 note). `compare: preview` with the category's phrase compares with how the catalog plays them: Bass → `bass` C3; Pads, Atmospheres, Arps & Sequences → `chord` C3; Drones → `chord` C2; Drums → `hits` C2; SFX → `chord` C4; Leads, Chimes, Chiptune → `arp-chord` C4; anything else → `arp-chord` C3. Its own `notes` or a `render_id` use `preview`, which suits loops and one-shots; `compare` overrides. The tags always come from the previews. `kind`, `plugin` (`current` = the hosted synth), `instrument`, `pack` filter the similar ones, so `kind: preset, plugin: current` finds catalog presets for this synth that sound like it. Sent as a 48 kHz mono 16-bit WAV, its first 30 s, peak at -1 dBFS; sample.cloud keeps nothing. Needs the user signed in; a 401 is retried with a fresh token, a 503 once after `Retry-After`. `SAMPLECLOUD_API` points it at another server, like the other cloud calls |
| `snapshot` | save / restore / delete / list the synth's whole sound, for A/B and to go back |
| `describe_patch` | what the synth's own state holds beyond its parameters, read through its profile: patch fields, collections such as the modulation matrix (source, destination, amount per used slot), vocabularies of allowed values |
| `edit_collection` | change or clear an item of a collection (a modulation connection), or add and remove one where the synth keeps them without slots (Surge XT's routes); Chameleon reloads the synth with it and checks the synth kept it (a synth that takes a state on its next audio block, as Surge XT does while it plays, is read back again for up to 2 s) |
| `list_assets`, `set_asset` | parts of a patch replaced whole, such as Vital's oscillator wavetables: what each slot holds, the library (the synth's own files and the ones inside installed presets), and putting one into a slot, from the library or made from frames (harmonic amplitudes, basic shapes or samples) |
| `read_asset` | a wavetable in readable form: per frame its harmonics (amplitude and phase, the form `set_asset` takes back), its shape at a few points, peak, RMS |
| `dump_state` | the synth's own state decoded as JSON or XML text (JUCE synths' XML, Surge XT's patch XML; or a part of it, an XML element with what it holds; long base64 strings shortened), or its bytes as text or hex when it is neither |
| `set_state_values` | change values at paths `dump_state` shows, for what no profile covers; checked after the synth reloads, rolled back if it did not keep them |
| `export_state`, `import_state` | the whole state for the assistant's own tools, and back: as a file in `%LOCALAPPDATA%\sample.cloud\chameleon\mcp\files\` (JSON, XML or bytes) or in the call itself (`inline: true`; `text` or `base64`), for clients that cannot reach that folder. XML gets its wrapping back (the JUCE block header; Surge XT's header and the current wavetables); a state that does not look like this synth's needs `force` |
| `set_preset_name` | name the current sound: Chameleon's preset title (saved with the project, the upload form's title) and the synth's own patch name where its JSON or XML state keeps one (Vital) |

**Synth profiles** (`profiles/*.json`, `src/synth_profile.h`) say where a synth keeps the parts of a
patch that are not parameters (its name, its modulation matrix) and how to read and change them: a
container decoder built into Chameleon (`json`, `juce-xml`, `surge`, and `u-he` for the `.h2p` patch
text of u-he synths) and paths inside it, with vocabularies that turn codes into names (or take
them from the state, as u-he's list of modulation sources), collections of fixed slots (Vital's,
Odin 2's and u-he's matrix, Podolski's arpeggiator steps) or
of elements that come and go (Surge XT's `<modrouting>` inside each destination parameter), and
assets (Vital's wavetables) with their library folders and a generator template. They are data, not
code. Built in: Vital, Odin 2, Surge XT, Vaporizer2, Podolski, TyrellN6, Zebralette 3 and BazilleCM. sample.cloud serves them too (`GET /v1/synth-profiles`,
fetched with the phrases, at most every 10 minutes, kept in
`%LOCALAPPDATA%\sample.cloud\chameleon\synth-profiles.json` for when it is out of reach): a
profile from there replaces the built-in one with the same `id`, and a new synth whose state a
built-in decoder reads needs no new Chameleon. Chameleon skips a served profile with a decoder it
lacks or a `requires.chameleon` newer than itself. A file in
`%LOCALAPPDATA%\sample.cloud\chameleon\profiles\` replaces both, so a profile can be tried
without a build or a server. The format is in `docs/synth-profiles.md` of the SampleCloud
repository; the served copies are in its `packages/core/synth-profiles/`.

The analysis (`src/host/sound_analysis.h`) has levels and clipping, stereo correlation and width,
the envelope (attack, decay, sustain, release, a level curve), and for the first note: the
fundamental and its error in cents, harmonics 1–16, odd/even balance, centroid, rolloff, flatness,
energy per band, the strongest peaks with note names, and brightness over time. The spectrogram is
time × log frequency (20 Hz–20 kHz, a line at every C), 90 dB of range.

Changes the assistant makes go to the synth the DAW plays, like turning its knobs: the project keeps
them, the host hears of the ones on an automation slot, and `snapshot restore` takes them back.
Renders use a separate instance at 48 kHz, so they never disturb the DAW's audio.

## Download and install

Builds are on the [Releases](https://github.com/agorka2000-droid/samplecloud-chameleon/releases)
page. **[docs/install.md](docs/install.md)** has the details for both platforms.

- **Windows 10/11 x64**: `SampleCloud-Chameleon-<version>-windows-x64-setup.exe` installs the CLAP to
  `C:\Program Files\Common Files\CLAP`, the VST3 to `C:\Program Files\Common Files\VST3` and the
  standalone app to Program Files, with a Start menu entry and an uninstaller ("Install for me
  only" uses `%LOCALAPPDATA%\Programs\Common` instead, without admin rights). The `.zip` has the
  same files to copy by hand. Not code-signed: at the SmartScreen warning click **More info >
  Run anyway**.
- **macOS 10.15+, Apple Silicon and Intel**: `SampleCloud-Chameleon-<version>-macos.pkg` installs the
  CLAP, VST3 and AU into `/Library/Audio/Plug-Ins` and the app into `/Applications`. It is not
  notarized (no paid Apple Developer account), so macOS refuses a double-click: **Control-click the
  package > Open > Open**, or **System Settings > Privacy & Security > Open Anyway**. What the
  installer puts in place then runs without further prompts.

`.github/workflows/release.yml` builds both on GitHub Actions. A tag `v<version>` (the version in
`CMakeLists.txt`) publishes them as a release; a manual run, or a push to a `ci/*` branch, keeps
them as workflow artifacts.

## Building

CMake 3.21+; Visual Studio 2022 on Windows, Xcode command line tools on macOS. The dependencies are
fetched at configure time: the VST3 SDK 3.8.0 (MIT), clap-wrapper 0.18.0, Dear ImGui 1.91.9b,
samplecloud-cpp, nlohmann/json, miniz 3.0.2 and cpp-httplib 0.63.0.

Windows:

```powershell
cmake -S . -B build
cmake --build build --config Release --target SampleCloudChameleon_clap SampleCloudChameleon_vst3 SampleCloudChameleon_standalone scc-test-host
```

The plugins end up in `build/plugins/CLAP/Release/SampleCloud Chameleon.clap` and
`build/plugins/VST3/SampleCloud Chameleon.vst3`, the app in
`build/plugins/Standalone-SampleCloudChameleon_standalone/Release/` (with `scc-scan.exe`, which it
needs next to it). Copy the plugins to your CLAP / VST3 folder, for example
`%LOCALAPPDATA%\Programs\Common\CLAP` or `C:\Program Files\Common Files\VST3`. The installer:
[Inno Setup](https://jrsoftware.org/isinfo.php) 6, then

```powershell
pwsh packaging/windows/stage.ps1 -BuildDir build -Config Release -OutDir dist/stage
iscc /DAppVersion=0.1.30 /DStageDir=dist\stage /DOutputDir=dist packaging\windows\chameleon.iss
```

macOS (a universal binary):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" -DSCC_BUILD_TESTS=OFF
cmake --build build --parallel --target SampleCloudChameleon_clap SampleCloudChameleon_vst3 SampleCloudChameleon_auv2 SampleCloudChameleon_standalone
packaging/macos/package.sh build 0.1.30 dist   # ad-hoc signs the bundles, builds dist/*.pkg
```

The bundles (`.clap`, `.vst3`, `.component`, `.app`) end up in `build/plugins`. Each carries the
plugin scanner in `Contents/Helpers/scc-scan`. A bundle copied by hand needs an ad-hoc signature
before Apple Silicon runs it: `codesign --force --deep -s - "SampleCloud Chameleon.clap"`.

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

`ctest -C Release` in `build` runs these with Surge XT and Odin 2 when they are installed, the unit
tests (`listen-test` checks the `listen` tool's default render and compare, audio, request, retries and summary
with a fake transport, no network; `audition-test` what Listen plays; `pattern-test` what a pattern plays, its loop, tempo and clean stop, and its `.mid`; `upload-test` the upload-config's `renders`, `sequences` and `phrases` (and that sample.cloud's phrases, `tools/phrases_fixture.json`, are Chameleon's own note for note), which renders an upload makes, the
upload request and which bytes go to each file; `preview-job-test` renders a preview and a note from Surge XT, each
from a fresh instance), and the crash guard: `scc-crashy.clap`, a test synth that crashes or throws where `SCC_CRASHY`
says (`create`, `init`, `activate`, `process`, `state`, `throw-process`), must be stopped with the host
still running, inside `scc-render` and inside Chameleon.

### Before a release

```
python -I -X utf8 tools/release_check.py
```

runs ctest, then every installed synth Chameleon was tried with, in CLAP and VST3: it plays, its
saved state plays the same, a preset of its own (Dexed's `.syx`, Surge's `.fxp`) changes the sound.
Then the pitch (Dexed's A3 at 44.1 and 48 kHz), and Chameleon in a host at 44.1 kHz with an MCP
client: the tools answer, the host lives on, and the synth in the DAW keeps its pitch after the
client rendered. `--quick` takes one format per synth, `--only Dexed` one synth, `--online` also
searches sample.cloud and loads a Dexed preset (into the signed-in user's library). It takes a few
minutes and exits 0 when everything passed.

### Crashes in a synth

Every hosted synth is behind a guard (`src/host/guarded_plugin.cpp`, Windows): a crash (an access
violation) or a C++ exception in a call into it is caught, the synth is stopped (silence, no more
calls, never destroyed) and the status line says what crashed; the DAW goes on. What the guard cannot
catch: a crash on the synth's own threads or in its window's messages, which the DAW delivers.

SAVIHost crashes (`SAVIHost.exe+0x2ed30`) when a CLAP plugin asks it for anything while its audio
runs (callback, restart, process, params rescan or flush, latency changed): it may handle the request
on the audio thread, where it finds no main window. Chameleon makes none of these requests in
SAVIHost (`ChameleonPlugin::Init`).

To find a crash afterwards (Windows): create the folder `%LOCALAPPDATA%\sample.cloud\chameleon\crash-dumps`.
From the next start Chameleon writes a minidump (`.dmp`) and a short `.txt` (exception, module and
offset) there for each of the first five crashes in the process: in Chameleon, the synth or the host,
caught or not (`src/win32/crash_dumps_win32.cpp`). Release builds keep a `.pdb` beside each binary in
`build/plugins` (not in the installer), so a dump of a build from this folder opens in Visual Studio or
WinDbg with Chameleon's function names.

Other tools:

- `scc-scan <clap|vst3> <module>` lists a module's plugin classes as JSON (what the scanner does).
- `scc-render <clap|vst3> <module> [--preset f] [--save-state f] [--load-state f] [--save-preset f]`
  hosts any synth directly and renders a WAV. `--save-preset` writes the file Upload would send. With `--phrase arp-chord|chord|bass|hits|note --root N` it plays
  sample.cloud's preview phrase (`note`: one note held 3 s) instead and prints the result as JSON; SampleCloud renders the Odin 2
  previews of its catalog this way. `--notes "C3:0:1.5:100,G3:0.5"` plays those notes instead
  (`NOTE[:start[:length[:velocity]]]`), `--analyze` prints the MCP render analysis and
  `--png <prefix>` writes its spectrogram and spectrum.

The MCP server without a DAW: `--serve <seconds>` keeps scc-test-host running (audio in real time,
the main thread pumped), and `SCC_MCP_PORT` with `SCC_MCP_TOKEN` (16+ characters) start the server
whatever the settings say, without changing them. `tools/mcp_client.py` then runs a list of tool
calls against it and saves the pictures and audio (`"${0.render_id}"` in the arguments takes a field of
an earlier call's result; `["$rpc", "resources/list", {}]` makes a plain JSON-RPC call):

```powershell
$env:SCC_MCP_PORT = "8799"; $env:SCC_MCP_TOKEN = "a-test-token-of-some-length"
Start-Process build\Release\scc-test-host.exe -ArgumentList '"build\plugins\CLAP\Release\SampleCloud Chameleon.clap" --plugin clap org.surge-synth-team.OB-Xf "C:\Program Files\Common Files\CLAP\Surge Synth Team\OB-Xf.clap" --serve 60'
python tools\mcp_client.py 8799 $env:SCC_MCP_TOKEN out calls.json   # calls.json: [["get_status", {}], ["render", {"notes": ["C3"]}]]
```

Development switches: `SCC_EDITOR_VIEW=plugin` opens the synth's editor, and
`SCC_EDITOR_PAGE=settings` opens the settings page (`settings:folders`, `settings:presets`,
`settings:ai` or `settings:account` opens that section; `upload` opens the upload form for the
loaded synth, `patterns` the Patterns page, where `SCC_EDITOR_PATTERN=n` plays the n-th one). `SCC_EDITOR_SCREENSHOT=file.bmp` saves an
ImGui frame (`SCC_EDITOR_SCREENSHOT_FRAME` picks which one). `SCC_EDITOR_SYNTH=<slug>` picks a synth
in the sidebar (`odin-2`), `SCC_EDITOR_LOAD=<name>` loads a synth without a preset (`surge`),
`SCC_EDITOR_MENU=1` opens the synth menu, and `SCC_EDITOR_GET=n` gets the n-th search result.
`SAMPLECLOUD_API` points the plugin at a development server.

## Layout

| Path | What |
| --- | --- |
| `src/host/` | hosting: `HostedPlugin` and its CLAP and VST3 implementations, preset file routes (`fxp`, `juce_state`, `preset_files`) |
| `src/chameleon_plugin.*` | the CLAP plugin: audio, swapping the hosted synth, state, GUI size |
| `src/plugin_registry.*`, `src/scan_process.*` | finding installed plugins, the out-of-process scan |
| `src/product_match.*` | installed plugins ↔ sample.cloud plugin products |
| `src/cloud_session.*` | sign-in, plugin products, preset search, downloads and uploads (background threads) |
| `src/patch_info.*` | the patch name, author, category and comment in a synth's state, for the upload form |
| `src/preview_job.*`, `src/host/preview_render.*` | the renders of an uploaded preset (its preview, a long note...): a fresh synth instance plays each phrase |
| `src/upload_plan.cpp` | the upload-config, which renders an upload makes, the upload request and its files (no network; `upload-test`) |
| `src/audition.*` | Listen in the upload form: the preview's notes played into the hosted synth, block by block (`audition-test`) |
| `src/pattern.*`, `src/pattern_player.*` | MIDI patterns: reading them, keys and rolls, the `.mid` to drag; the loop through the hosted synth (`pattern-test`) |
| `src/phrase_book.*` | the phrases as sample.cloud sends them (upload-config, `GET /v1/phrases`): their notes at a root, Chameleon's own copy as the fallback |
| `src/editor_ui.*`, `src/win32/`, `src/mac/` | the ImGui editor and its Win32 / Direct3D 11 and Cocoa / Metal windows |
| `src/mcp/`, `src/host/sound_analysis.*` | the MCP server and its tools; the analysis and pictures of a render |
| `tools/` | `scc-test-host`, `scc-scan`, `scc-render`, `mcp_client.py`, `release_check.py`, the ctests, `test_plugins/crashy_clap.cpp` |
| `tests/data/` | files the checks load: `dexed-celesta.syx` (a Dexed cartridge from sample.cloud's Yingchun Soul pack, CC0) |
| `packaging/` | the Windows installer (Inno Setup) and the macOS installer package |

## Known limits (milestone 1)

- macOS: the build, the installer package, the scanner and the AU validation (`auval`) are checked
  on GitHub Actions, but the editor has not been tried in a DAW on a Mac yet. Chameleon hosts CLAP
  and VST3 synths there; hosting Audio Units comes later. `scc-test-host` is Windows only.
- No Linux build yet.
- No VST2: Chameleon is not built as a VST2 (Steinberg no longer licenses it), and it does not load
  VST2 synths yet. [docs/vst2.md](docs/vst2.md) has what is possible and the plan.
- Hosted synths run in Chameleon's process. The scan is protected; loading a synth that crashes
  takes the DAW down, as it would without Chameleon.
- Slots are continuous 0–1 parameters with a default of 0: a DAW cannot know a synth's steps or
  defaults when it reads the list. The text shown for a value is the synth's own.
- One stereo output, no audio input (instruments only); effects are listed but not offered.
- The synth menu has one row per synth: a synth installed as CLAP and VST3 loads the build Settings
  prefer (CLAP by default; the menu has the same switch), and a right-click loads the other one.
  Catalog presets are the synth's own files and apply to either build.
- An uploaded `.clap-preset` or `.vstpreset` applies to both builds of a synth when they keep the
  same state, as JUCE synths do (Vital, Odin 2, Surge XT and most others): the VST3 build's
  component state is the CLAP build's state with layers around it, a VST2 header and program or
  bank in front and JUCE's private data (the bypass) at the end. Chameleon takes the layers off one
  and puts the other build's on (`src/host/state_layers.h`). When the build Settings prefer does not
  take such a preset, the build it was saved from loads for it.
- The catalog has the factory presets of Surge XT, Odin 2, Six Sines, Monique, OB-Xf and Firefly
  Synth 2, with audio
  previews. Other synths are matched by their ids but have no presets in the catalog yet.

## License

MIT (see `LICENSE`). The third-party code it is built from, and its licenses, are listed in
`THIRD_PARTY_NOTICES.md`. The names and logos are not covered by the MIT license; see
`TRADEMARKS.md` before you ship a modified build. Presets come from sample.cloud under their own
licenses. Each preset's page names its author and license.
