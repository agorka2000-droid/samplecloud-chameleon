#!/bin/bash
# Signs the macOS build of SampleCloud Chameleon ad hoc and packs it into one installer package:
#
#   packaging/macos/package.sh <build dir> <version> <output dir>
#
# The package installs the CLAP, VST3 and AU into /Library/Audio/Plug-Ins/{CLAP,VST3,Components} and
# the standalone app into /Applications; the installer's Customize button picks among them.
#
# No Apple Developer ID here: the bundles get an ad-hoc signature (Apple Silicon runs no code
# without one) and the package is unsigned, so Gatekeeper asks before it opens (docs/install.md).
set -euo pipefail

build=$1
version=$2
out=$3
name="SampleCloud Chameleon"
id="cloud.sample.chameleon"
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
plugins="$build/plugins"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$out"

bundle() { # the bundle of one format, wherever under plugins/ the generator put it
    local found
    found=$(find "$plugins" -name "$name.$1" -maxdepth 3 -prune | head -1)
    [ -n "$found" ] || { echo "missing $name.$1 under $plugins" >&2; exit 1; }
    echo "$found"
}

# --- the license texts of what the binaries are built from (THIRD_PARTY_NOTICES.md) ---
licenses="$work/licenses"
mkdir -p "$licenses"
cp "$repo/LICENSE" "$repo/THIRD_PARTY_NOTICES.md" "$repo/TRADEMARKS.md" "$licenses/"
dep_license() { # <name> <folder>...
    local name=$1 dir f
    shift
    for dir in "$@"; do
        [ -d "$dir" ] || continue
        f=$(find "$dir" -maxdepth 1 -type f \( -name 'LICEN[CS]E*' -o -name 'COPYING*' -o -name 'OFL*' \) | head -1)
        if [ -n "$f" ]; then cp "$f" "$licenses/$name-$(basename "$f")"; return; fi
    done
    echo "no license file for $name in $*" >&2
    exit 1
}
dep_license vst3sdk "$build/_deps/vst3sdk-src"
dep_license clap-wrapper "$build/_deps/clap-wrapper-src"
dep_license clap "$build/_deps/clap-wrapper-build/cpm/clap" "$build/cpm/clap"
dep_license imgui "$build/_deps/imgui-src"
dep_license samplecloud-cpp "$build/_deps/samplecloud-src"
dep_license nlohmann-json "$build/_deps/nlohmann_json-src"
dep_license miniz "$build/_deps/miniz-src"
dep_license cpp-httplib "$build/_deps/httplib-src"
dep_license ibm-plex "$repo/resources/fonts"

# --- ad-hoc signatures, the scanner inside each bundle first ---
for ext in clap vst3 component app; do
    b=$(bundle "$ext")
    rm -rf "$b/Contents/Resources/licenses"
    mkdir -p "$b/Contents/Resources"
    cp -R "$licenses" "$b/Contents/Resources/licenses"
    [ -x "$b/Contents/Helpers/scc-scan" ] || { echo "missing scc-scan in $b" >&2; exit 1; }
    codesign --force --sign - --timestamp=none "$b/Contents/Helpers/scc-scan"
    codesign --force --sign - --timestamp=none "$b"
    codesign --verify --strict --verbose=1 "$b"
    exe="$b/Contents/MacOS/$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$b/Contents/Info.plist")"
    archs=$(lipo -archs "$exe")
    echo "$b: $archs"
    for a in arm64 x86_64; do
        [[ " $archs " == *" $a "* ]] || { echo "$exe lacks $a (configure with CMAKE_OSX_ARCHITECTURES=\"arm64;x86_64\")" >&2; exit 1; }
    done
done

# --- one component package per format ---
component() { # <ext> <short id> <install location>
    local root="$work/root-$2"
    mkdir -p "$root"
    ditto "$(bundle "$1")" "$root/$name.$1"
    pkgbuild --analyze --root "$root" "$work/$2.plist" >/dev/null
    # Install where the package says, never over a copy that sits somewhere else ("relocation").
    local n
    n=$(/usr/libexec/PlistBuddy -c 'Print' "$work/$2.plist" | grep -c 'BundleIsRelocatable' || true)
    for ((i = 0; i < n; i++)); do
        /usr/libexec/PlistBuddy -c "Set :$i:BundleIsRelocatable false" "$work/$2.plist"
    done
    pkgbuild --root "$root" --component-plist "$work/$2.plist" --identifier "$id.$2" --version "$version" \
        --install-location "$3" "$work/pkgs/$2.pkg"
}
mkdir -p "$work/pkgs" "$work/resources"
component clap clap "/Library/Audio/Plug-Ins/CLAP"
component vst3 vst3 "/Library/Audio/Plug-Ins/VST3"
component component au "/Library/Audio/Plug-Ins/Components"
component app app "/Applications"

# --- the product: a choice per component ---
cp "$repo/LICENSE" "$work/resources/LICENSE.txt"
cat > "$work/distribution.xml" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>$name $version</title>
    <license file="LICENSE.txt"/>
    <options customize="allow" require-scripts="false" rootVolumeOnly="true" hostArchitectures="arm64,x86_64"/>
    <volume-check><allowed-os-versions><os-version min="10.15"/></allowed-os-versions></volume-check>
    <choices-outline>
        <line choice="clap"/>
        <line choice="vst3"/>
        <line choice="au"/>
        <line choice="app"/>
    </choices-outline>
    <choice id="clap" title="CLAP plugin" description="$name.clap in /Library/Audio/Plug-Ins/CLAP"><pkg-ref id="$id.clap"/></choice>
    <choice id="vst3" title="VST3 plugin" description="$name.vst3 in /Library/Audio/Plug-Ins/VST3"><pkg-ref id="$id.vst3"/></choice>
    <choice id="au" title="Audio Unit" description="$name.component in /Library/Audio/Plug-Ins/Components (Logic Pro, GarageBand)"><pkg-ref id="$id.au"/></choice>
    <choice id="app" title="Standalone app" description="$name.app in /Applications: runs without a DAW"><pkg-ref id="$id.app"/></choice>
    <pkg-ref id="$id.clap" version="$version">clap.pkg</pkg-ref>
    <pkg-ref id="$id.vst3" version="$version">vst3.pkg</pkg-ref>
    <pkg-ref id="$id.au" version="$version">au.pkg</pkg-ref>
    <pkg-ref id="$id.app" version="$version">app.pkg</pkg-ref>
</installer-gui-script>
EOF
pkg="$out/SampleCloud-Chameleon-$version-macos.pkg"
productbuild --distribution "$work/distribution.xml" --package-path "$work/pkgs" --resources "$work/resources" "$pkg"
(cd "$out" && shasum -a 256 "$(basename "$pkg")" > "$(basename "$pkg").sha256")
ls -l "$out"
