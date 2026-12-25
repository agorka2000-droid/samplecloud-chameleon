// A synth that cannot read a preset may show a message box of its own ("Preset file is corrupted")
// that names neither itself nor the file. While a DialogLabel lives, the boxes that open on this
// thread get the label in front of their title, and their text is kept. Windows only: elsewhere it
// does nothing.
#pragma once

#include <string>

namespace scc::host
{
class DialogLabel
{
public:
    explicit DialogLabel(std::string label);
    ~DialogLabel();
    DialogLabel(const DialogLabel&) = delete;
    DialogLabel& operator=(const DialogLabel&) = delete;

    /// What the first box said (its title when the text cannot be read); empty: none opened.
    const std::string& Message() const { return m_message; }

private:
    std::string m_label, m_message;
    DialogLabel* m_outer = nullptr; ///< the one it replaced on this thread
    void* m_hook = nullptr;
    friend struct DialogLabelHook;
};
} // namespace scc::host
