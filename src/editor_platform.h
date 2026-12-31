#pragma once
// OS services the editor needs. One implementation per platform (win32/editor_platform_win32.cpp,
// mac/editor_platform_mac.mm, linux/editor_platform_linux.cpp).

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace scc::platform
{

/// Native "open preset file" dialog, modal to nativeParent (HWND / NSView* / X11 Window). Returns a UTF-8 path.
std::optional<std::string> PickPresetFile(void* nativeParent, const std::string& initialUtf8Path);

/// Native folder picker, modal to nativeParent. Returns a UTF-8 path.
std::optional<std::string> PickFolder(void* nativeParent, const std::string& title, const std::string& initialUtf8Path);

/// Shows a folder in the file manager; false if it is not there or could not be opened.
bool OpenFolder(const std::string& utf8Path);

/// UI font files to try, in order: {regular, semibold}. Missing files fall back to ImGui's default font.
std::vector<std::filesystem::path> UIFontFiles();

/// Opens a URL in the default browser.
void OpenUrl(const char* url);

/// Decodes an image file (JPEG, PNG) into 8-bit RGBA, rows top to bottom; false if it cannot.
bool DecodeImage(const std::string& utf8Path, int& width, int& height, std::vector<unsigned char>& rgba);

/// Starts a system drag of a file out of the editor (into a DAW or a folder) while the left button is
/// held; nativeView: the editor's own (HWND / NSView*). On Windows it runs until the button comes up;
/// ended is called when the drag is over, on the main thread. False when it did not start.
bool DragFileOut(void* nativeView, const std::string& utf8Path, std::function<void()> ended);

/// A repeating timer on the calling (main) thread's message loop; returns its id (0 if none).
int StartTimer(unsigned intervalMs, std::function<void()> fn);
void StopTimer(int id);

} // namespace scc::platform
