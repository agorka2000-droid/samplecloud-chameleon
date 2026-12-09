# Third-party code

SampleCloud Chameleon itself is MIT-licensed (`LICENSE`). It is built from the following projects;
binary releases must carry their license texts.

| Component | Where | License |
|---|---|---|
| [VST 3 SDK](https://github.com/steinbergmedia/vst3sdk) 3.8 (hosting classes, preset files, base) | fetched by CMake | MIT |
| [CLAP SDK](https://github.com/free-audio/clap) | fetched by clap-wrapper | MIT |
| [clap-wrapper](https://github.com/free-audio/clap-wrapper) | fetched by CMake | MIT |
| [Dear ImGui](https://github.com/ocornut/imgui) | fetched by CMake | MIT |
| [samplecloud-cpp](https://github.com/agorka2000-droid/samplecloud-cpp) | fetched by CMake | MIT |
| [JSON for Modern C++](https://github.com/nlohmann/json) 3.11.3 | fetched by samplecloud-cpp | MIT |
| [miniz](https://github.com/richgel999/miniz) 3.0.2 (zlib streams of compressed presets) | fetched by CMake | MIT |
| [cpp-httplib](https://github.com/yhirose/cpp-httplib) 0.63.0 (the HTTP server of the MCP server) | fetched by CMake | MIT |
| [Windows Implementation Libraries (WIL)](https://github.com/microsoft/wil) (headers; the Windows standalone app's window) | fetched by clap-wrapper | MIT |
| [IBM Plex Sans Condensed](https://github.com/IBM/plex) (from [google/fonts](https://github.com/google/fonts/tree/main/ofl/ibmplexsanscondensed)), built into the editor | `resources/fonts` | SIL Open Font License 1.1 (`resources/fonts/OFL.txt`) |

`src/host/juce_state.cpp` reads and writes the data layouts JUCE plugins use for presets and state
(the binary ValueTree, the `copyXmlToBinary` block). It is written from those layouts and contains
no JUCE code.

`src/host/fxp.cpp` reads the VST 2 preset file layout (`.fxp` / `.fxb`); it uses no VST 2 SDK code.

VST is a registered trademark of Steinberg Media Technologies GmbH. CLAP is a plugin standard by
the Free Audio community.
