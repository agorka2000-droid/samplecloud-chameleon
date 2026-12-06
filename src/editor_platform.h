#pragma once
// OS services the editor needs. One implementation per platform (win32/editor_platform_win32.cpp,
// mac/editor_platform_mac.mm, linux/editor_platform_linux.cpp).

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace scp::platform
{

/// Native "open .sfz" dialog, modal to nativeParent (HWND / NSView* / X11 Window). Returns a UTF-8 path.
std::optional<std::string> PickSfzFile(void* nativeParent, const std::string& initialUtf8Path);

/// Native folder picker, modal to nativeParent. Returns a UTF-8 path.
std::optional<std::string> PickFolder(void* nativeParent, const std::string& title, const std::string& initialUtf8Path);

/// Shows a folder in the file manager.
/// Shows a folder in the file manager; false if it is not there or could not be opened.
bool OpenFolder(const std::string& utf8Path);

/// UI font files to try, in order: {regular, semibold}. Missing files fall back to ImGui's default font.
std::vector<std::filesystem::path> UIFontFiles();

/// Opens a URL in the default browser.
void OpenUrl(const char* url);

/// Decodes an image file (JPEG, PNG) into 8-bit RGBA, rows top to bottom; false if it cannot.
bool DecodeImage(const std::string& utf8Path, int& width, int& height, std::vector<unsigned char>& rgba);

} // namespace scp::platform
