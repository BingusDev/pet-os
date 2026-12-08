/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "view/alice_view.h"
#include "viewmodel/chips/terminal_chip.h"

#include <array>
#include <cstdint>
#include <string>

namespace view {

// TERMINAL screens from mockups/comms.html: 3 host list, 4 shell, 5 Ask Alice.
class TerminalView : public ChipView {
public:
    TerminalView(lv_obj_t* root, const AliceFonts& fonts);
    ~TerminalView() override;
    lv_obj_t* screen() const override { return frame_.screen; }
    void render(const viewmodel::ChipModule& chip) override;

private:
    void set_title(const std::string& value);
    void set_tag(const std::string& value, uint32_t color);
    void set_footer(const std::string& value);
    void render_hosts(const viewmodel::chips::TerminalChip& term);
    void render_shell(const viewmodel::chips::TerminalChip& term);
    void render_ask(const viewmodel::chips::TerminalChip& term);

    AliceFonts fonts_;
    ChipFrame frame_;
    lv_obj_t* hosts_{nullptr};
    lv_obj_t* shell_{nullptr};
    std::array<lv_obj_t*, viewmodel::chips::TerminalChip::kRows> rows_{};
    lv_obj_t* cursor_{nullptr};
    lv_obj_t* ask_{nullptr};

    // Diff cache so 500 ms cursor blink only toggles cursor_.
    bool rendered_{false};
    viewmodel::chips::TerminalChip::Mode mode_{viewmodel::chips::TerminalChip::Mode::Hosts};
    std::string title_;
    std::string tag_;
    uint32_t tag_color_{0};
    std::string footer_;
    bool shell_rendered_{false};
    std::array<std::string, viewmodel::chips::TerminalChip::kRows> row_text_{};
    bool cursor_shown_{false};
    int cursor_x_{-1};
    int cursor_y_{-1};
};

} // namespace view
