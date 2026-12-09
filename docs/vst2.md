# VST2: what is possible and the plan

Status: **not started.** This note records what was found out and the plan, so the work can start
from here. It is not legal advice.

## Chameleon as a VST2 plugin: no

- Steinberg stopped the VST2 SDK in October 2018 (VST 3 SDK 3.6.11 dropped it) and has not signed
  new VST2 license agreements since. Only developers who signed the VST2 agreement before that may
  still ship VST2 plugins.
- Downloading the old SDK was not enough: shipping needed the signed agreement. We do not have one.
- clap-wrapper, which builds Chameleon's VST3, AU and standalone versions, has no VST2 target.

So Chameleon ships as CLAP, VST3, AU (macOS) and a standalone app, and never as a VST2.

## Loading VST2 synths inside Chameleon: possible, planned

Some synths exist only as VST2 (on the development machine: MPC Beats). Hosting them needs the VST2
ABI (`AEffect`, the opcodes, `VSTPluginMain`), not Steinberg's code.

### Which header

| Header | Origin | License | Fits Chameleon (MIT)? |
|---|---|---|---|
| Steinberg VST2 SDK | Steinberg | needs the signed VST2 agreement | no |
| A translation of it (for example the Delphi units of DAV) | a port of Steinberg's headers, so a derivative of them | as the SDK | no |
| VeSTige (`vestige.h`, from LMMS; used by Ardour, Carla, Qtractor, MusE) | reverse engineered | GPL v2 | no: it would make Chameleon GPL |
| FST (Free Studio Technology) | reverse engineered | GPL | no, for the same reason |
| [Xaymar/vst2sdk](https://github.com/Xaymar/vst2sdk) | clean-room reverse engineering | BSD-3-Clause | **yes** |

DPF (DISTRHO Plugin Framework) moved from VeSTige to Xaymar/vst2sdk in 2022 for the same reason.
Check its LICENSE file again at the commit we pin.

### Risks

- Steinberg holds the VST trademark, and its VST2 agreement forbids reverse engineering for those
  who signed it. In June 2018 a DMCA notice from Steinberg removed a copy of `aeffectx.h` from
  GitHub. Open-source hosts have loaded VST2 plugins through such headers for years; the takedowns
  we know of were of Steinberg's own files.
- The author of vst2sdk asks users to check with a lawyer before using it in a paid product.
- Name it as compatibility only: "VST 2 plugins" in the folder list and the format column, never a
  Steinberg logo or "VST" in Chameleon's own name.

### How to bring it in

As a pinned dependency in `cmake/Dependencies.cmake`, like every other dependency (the repository
has no git submodules):

```cmake
FetchContent_Declare(vst2sdk
    GIT_REPOSITORY https://github.com/Xaymar/vst2sdk.git
    GIT_TAG <commit>)
```

Nothing of it is copied into this repository. Keep a fork as a fallback source in case the upstream
repository goes away. Add it to `THIRD_PARTY_NOTICES.md`, and its license to the installer and the
macOS package (`packaging/windows/stage.ps1`, `packaging/macos/package.sh`).

### The work

1. `host::Format::Vst2`, with "VST2" in the UI, the plugin cache and the saved state.
2. Folders (`PluginRegistry::Folders`):
   - Windows: `HKLM\SOFTWARE\VST\VSTPluginsPath`, `C:\Program Files\VSTPlugins`,
     `C:\Program Files\Steinberg\VstPlugins`, `C:\Program Files\Common Files\VST2`,
     `C:\Program Files\Common Files\Steinberg\VST2`.
   - macOS: `/Library/Audio/Plug-Ins/VST` and `~/Library/Audio/Plug-Ins/VST` (`.vst` bundles).
   - Only 64-bit DLLs that export `VSTPluginMain` (or `main`); a DLL that is not a plugin is skipped
     by the scanner, which already runs in a child process.
3. Scanning (`scc-scan`): load, call `VSTPluginMain` with a minimal host callback, read the name,
   vendor, version, unique id and the "is synth" flag, close.
4. Hosting (`src/host/vst2_hosted.cpp`, next to `clap_hosted.cpp` and `vst3_hosted.cpp`):
   - the host callback (`audioMasterVersion`, `audioMasterGetTime`, `audioMasterAutomate`,
     `audioMasterSizeWindow`, `audioMasterGetSampleRate` / `BlockSize`, `canDo`);
   - `effOpen`, sample rate and block size, `effMainsChanged`, `processReplacing` (and
     `processDoubleReplacing` if the plugin has it);
   - MIDI as `VstEvents` before each block;
   - parameters through `getParameter` / `setParameter` and their names;
   - the editor: `effEditGetRect`, `effEditOpen` into the HWND / NSView Chameleon gives it,
     `effEditIdle` on the timer;
   - state as chunks (`effGetChunk` / `effSetChunk`) when the plugin has `effFlagsProgramChunks`,
     otherwise the parameter values.
5. Presets: `.fxp` / `.fxb` already parse for VST3 synths that use them; apply them to VST2
   synths as chunks or as parameter lists.
6. MCP: the parameter tools work through the same `HostedPlugin` interface.
7. Tests: the scanner and the host against a VST2 synth built from vst2sdk's examples, in CI on
   Windows and macOS.
8. Docs: README, `docs/install.md` (where VST2 synths are looked for), THIRD_PARTY_NOTICES.

Estimate: one to two days, most of it the editor and state handling.
