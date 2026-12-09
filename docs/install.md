# Installing SampleCloud Chameleon

Chameleon comes as a plugin (CLAP and VST3 on Windows and macOS, and an Audio Unit on macOS) and as
a standalone app that runs without a DAW. Downloads are on the
[Releases](https://github.com/agorka2000-droid/samplecloud-chameleon/releases) page.

Chameleon loads the synths you already have, so install those too (Surge XT, Odin 2 and the others
the preset browser lists). Browsing and downloading presets needs a free sample.cloud account.

## Windows 10 / 11 (x64)

### With the installer

1. Download `SampleCloud-Chameleon-<version>-windows-x64-setup.exe` and run it.
2. The installer is not code-signed, so SmartScreen may show "Windows protected your PC". Click
   **More info**, then **Run anyway**.
3. Choose **Install for all users** (needs administrator rights) or **Install for me only**.
4. Pick what to install (all three by default):

   | Component | For all users | For you only |
   | --- | --- | --- |
   | CLAP plugin | `C:\Program Files\Common Files\CLAP\SampleCloud Chameleon.clap` | `%LOCALAPPDATA%\Programs\Common\CLAP\` |
   | VST3 plugin | `C:\Program Files\Common Files\VST3\SampleCloud Chameleon.vst3` | `%LOCALAPPDATA%\Programs\Common\VST3\` |
   | Standalone app | `C:\Program Files\SampleCloud Chameleon\` | `%LOCALAPPDATA%\Programs\SampleCloud Chameleon\` |

   The app gets a Start menu entry (and a desktop shortcut if you tick it).
5. Rescan plugins in your DAW.

To uninstall, use **Settings > Apps** (or **Control Panel > Programs and Features**), or the
"Uninstall SampleCloud Chameleon" entry in the Start menu. Your settings, downloaded presets and
sign-in stay in `%LOCALAPPDATA%\sample.cloud`; delete that folder to remove them too.

Unattended installs: `setup.exe /VERYSILENT /SUPPRESSMSGBOXES` (for all users, from an elevated
prompt) or add `/CURRENTUSER` (for the current user only). `/COMPONENTS="clap,vst3"` leaves the app
out.

### From the zip

`SampleCloud-Chameleon-<version>-windows-x64.zip` has the same files. Copy the `.clap` file and the
`.vst3` folder to the folders in the table above. Keep `SampleCloud Chameleon.exe` and `scc-scan.exe`
together in any folder: the app uses `scc-scan.exe` to look into plugin files.

## macOS 10.15 or later (Apple Silicon and Intel)

### With the installer package

1. Download `SampleCloud-Chameleon-<version>-macos.pkg`.
2. The package is not notarized by Apple (that needs a paid Apple Developer account), so a
   double-click says it "cannot be opened because Apple cannot check it for malicious software"
   (or "is from an unidentified developer"). Open it anyway, one of two ways:
   - **Control-click** (or right-click) the `.pkg` in Finder, choose **Open**, then **Open** in the
     dialog; or
   - double-click it once and close the warning, then open **System Settings > Privacy & Security**,
     scroll to the message about "SampleCloud-Chameleon-….pkg" and click **Open Anyway** (macOS 15
     asks for your password here).
3. Follow the installer. **Customize** picks the parts; all four are on by default:

   | Component | Installed to |
   | --- | --- |
   | CLAP plugin | `/Library/Audio/Plug-Ins/CLAP/SampleCloud Chameleon.clap` |
   | VST3 plugin | `/Library/Audio/Plug-Ins/VST3/SampleCloud Chameleon.vst3` |
   | Audio Unit (Logic Pro, GarageBand, …) | `/Library/Audio/Plug-Ins/Components/SampleCloud Chameleon.component` |
   | Standalone app | `/Applications/SampleCloud Chameleon.app` |

4. Rescan plugins in your DAW. Logic Pro checks new Audio Units at its next start; if Chameleon does
   not show up, run `killall -9 AudioComponentRegistrar` in Terminal and start Logic again.

The files the installer puts in place are not quarantined, so the plugins and the app open without
further prompts. The binaries are universal (arm64 and x86_64) and carry an ad-hoc signature,
which Apple Silicon requires to run any code.

### If macOS still blocks the app or a plugin

This happens only to copies that came another way than the installer (a zip, a copy from another
Mac). Remove the quarantine flag in Terminal, for the item you copied:

```sh
xattr -dr com.apple.quarantine "/Applications/SampleCloud Chameleon.app"
xattr -dr com.apple.quarantine "/Library/Audio/Plug-Ins/CLAP/SampleCloud Chameleon.clap"
```

To uninstall, delete the four items from the table above. Settings, downloaded presets and sign-in
are in `~/Library/Application Support/sample.cloud`.

## The standalone app

The app is Chameleon in a window of its own: the same preset browser and synth view as the plugin,
with your audio interface and MIDI keyboard instead of a DAW.

- **Audio and MIDI devices**: on Windows right-click the title bar (or press Alt+Space) and choose
  **Audio/MIDI Settings**; on macOS choose **SampleCloud Chameleon > Audio/MIDI Settings**. Pick
  the output device, sample rate, buffer size and the MIDI inputs to play from.
- The same Windows menu, and the **File** menu on macOS, save and load the state (the synth and its
  sound) to a file, reset it, and turn **Restore Last Session** on or off.
- The app finds the same plugins as the DAW plugin, in the standard CLAP and VST3 folders and the
  folders you add under **Settings > Plugin folders**. **Settings > Plugins** lists what it found.

## Loading a synth without a preset

Picking a preset loads its synth. To start from the synth instead, click the synth button at the
top left (**Choose a synth**) and pick one, or click **Load** next to it in **Settings > Plugins**.
Chameleon then lists only that synth's presets on sample.cloud; click **All installed** in the
sidebar to see every synth's again. With a synth picked in the sidebar, **Load <synth>** under the
list loads it without a preset too.

A synth that sample.cloud has no presets for yet is listed in the sidebar while it is loaded, with
0 presets. Chameleon says so in place of the list and offers to open the synth's editor or to upload
its current sound. A preset of another synth loads that synth in its place.
