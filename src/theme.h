#pragma once
// Editor color themes. The editor reads every color from the current theme, so a theme change
// applies on the next frame.

#include <cstdint>
#include <string>
#include <vector>

namespace scp
{

struct Theme
{
    const char* id;
    const char* name;
    const char* blurb;

    // window and panels
    uint32_t bg, panel, panel2, border, text, textDim;
    // accent: arcs, lit LEDs, the open page; accentText: accent-colored text (on panels and on
    // accentFill); accentFill: a selected button (with its hover / pressed shades)
    uint32_t accent, accentText, accentFill, accentFillHover, accentFillActive;
    uint32_t ok, warn, error;
    // controls
    uint32_t hover, pressed, frameHover, frameActive, header, headerHover, headerActive;
    // the little screens (envelope, filter, effects) and the meter
    uint32_t screen, screenLine, screenLine2, screenText, screenGrid;
    // keyboard
    uint32_t keyWhite, keyBlack, keyWhiteSilent, keyBlackSilent, keyMarkWhite, keyMarkBlack;
    uint32_t keyDownWhite, keyDownBlack, keySwitchWhite, keySwitchBlack;
    // knobs and the fader cap
    uint32_t knobFace, knobHover, knobPointer, capFace, capHover;

    // Skeuomorphic touches; flat themes leave them off.
    bool skeuo = false;
    uint32_t panelTop = 0, panelBottom = 0; ///< gradient of the panels
    int cheeks = 0;                         ///< side cheeks: 0 none, 1 wood, 2 metal
    uint32_t cheek = 0;                     ///< their base color
    bool brushed = false;                   ///< brushed-metal texture on the window
    int knobStyle = 0;                      ///< 0 flat, 1 knurled metal, 2 black with a metal cap, 3 black with a colored cap
    uint32_t knobCap = 0;
    bool ledMeter = false;                  ///< meter in LED segments
    bool lcdGrid = false;                   ///< pixel grid on the screens
    uint32_t felt = 0;                      ///< strip above the keys, 0 = none
};

/// Every theme, the default first.
const std::vector<Theme>& Themes();
/// The theme in use.
const Theme& Th();
/// Uses the theme with this id (the default if there is none).
void UseTheme(const std::string& id);

} // namespace scp
