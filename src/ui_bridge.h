// MGPU Bridge - the single-panel handoff to REFramework's menu (2026-12-06). See ui_bridge usage in
// dllmain.cpp's draw_mgpu_overlay and re_provider.cpp's two exports.
//
// THE PROBLEM THIS SOLVES, in the user's words: "two panels, two hotkeys, and they fight over the
// keyboard". The bridge's panel is a tab inside ReShade's overlay (Home); the framework's menu is its
// own overlay (Insert). Two ImGui contexts with two device hooks cannot be merged into one window -
// what CAN be one is the SHELL: this panel is the only entry point, it opens the framework menu on
// request, and while that menu is up this panel draws nothing and the framework swallows Home so
// ReShade's overlay cannot stack on top of it. One visible panel at a time, one hotkey (Home), and
// the keyboard belongs to whichever panel is actually on screen.
#pragma once

namespace mgpu
{
namespace ui_bridge
{
// The framework reports its menu state every frame (export mgpu_ui_rf_menu). True = its overlay is the
// visible UI, so this panel must draw nothing and take no input.
bool rf_menu_open();
void set_rf_menu_open(bool on);

// The panel's button sets a request; the framework polls it once a frame (export
// mgpu_ui_take_rf_request) and opens its menu when it reads true. Consumed on read.
void request_rf();
bool take_rf_request();
}   // namespace ui_bridge
}   // namespace mgpu
