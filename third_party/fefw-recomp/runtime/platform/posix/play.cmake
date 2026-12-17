# SPDX-License-Identifier: GPL-3.0-or-later
# Both the local player build and the source kit need these inputs to generate menu_fonts.inc.
set(nxrt_menu_inputs
    "${nxrt_root}/cmake/menu_fonts.cmake"
    "${nxrt_root}/assets/fonts/SkyMenu.ttf"
    "${nxrt_root}/assets/fonts/SkyMenuItalic.ttf"
    "${nxrt_root}/assets/fonts/SkyMenuHan.otf")

set(nxrt_play_sources
    "${nxrt_root}/platform/posix/play_host.cpp"
    "${nxrt_root}/src/gfx/overlay.cpp"
    "${nxrt_root}/src/gfx/fps_stats.cpp"
    "${nxrt_root}/src/gfx/extras/overlay_composite.cpp"
    "${nxrt_root}/src/gfx/extras/nav_ribbon.cpp"
    "${nxrt_root}/src/gfx/play/menu_mouse_math.cpp"
    "${nxrt_root}/src/gfx/play/pad_orient.cpp"
    "${nxrt_root}/src/gfx/play/play.cpp"
    "${nxrt_root}/src/gfx/play/play_camlook.cpp"
    "${nxrt_root}/src/gfx/play/play_config.cpp"
    "${nxrt_root}/src/gfx/play/play_display.cpp"
    "${nxrt_root}/src/gfx/play/play_engine.cpp"
    "${nxrt_root}/src/gfx/play/play_fastboot.cpp"
    "${nxrt_root}/src/gfx/play/play_game.cpp"
    "${nxrt_root}/src/gfx/play/play_hints.cpp"
    "${nxrt_root}/src/gfx/play/play_selftest.cpp"
    "${nxrt_root}/src/gfx/play/play_types.cpp"
    "${nxrt_root}/src/gfx/play/play_ui.cpp"
    "${nxrt_root}/src/gfx/play/play_ui_style.cpp"
    "${nxrt_root}/src/gfx/play/play_ui_about.cpp"
    "${nxrt_root}/src/gfx/play/play_ui_fastboot.cpp"
    "${nxrt_root}/src/gfx/play/play_vpad.cpp"
    "${nxrt_root}/src/gfx/play/prompt_resolve.cpp"
    "${nxrt_root}/src/gfx/play/prompts.cpp")
