# Settings: the two files, the two layers, and who maintains what

There are two settings systems in this build, and they are read by different code:

| file | who reads it | what it holds | gate |
|---|---|---|---|
| `nxrt.ini` | the runtime (`src/**`) | behaviour of the runtime: rendering switches, media, memory, fs | `config/keys.tsv` + `tools/ci/config_table.py --check` |
| `controls.ini` | the play layer (`src/gfx/play/**`) | the settings page: window, resolution, upscale, audio, HDR, input, the menu itself | `tools/ci/check_play_settings.py` |

`nxrt.ini` is documented key by key in `third_party/fefw-recomp/runtime/docs/CONFIG.md`. `controls.ini` is written by
the settings page and read back at start; it is not documented per key, which is why the symmetry check exists.

## Handheld controls and language

Press **Minus + Plus** (Select + Start) together or **F1** to open or close settings.
Use **L/R** to change tabs, the D-pad to move and adjust values, and **ZR** to apply and save.
The default chord can be changed with `[gfx] overlay_pad` in `nxrt.ini`.
On a keyboard, use **Q/E** or **Page Up/Page Down** to switch tabs, the arrow keys to
select and adjust, and **S** to save. You can also drag the diamond on a slider.
**B** or **Esc** goes back. Closing with pending edits offers Save, Discard and Cancel.

On **Display**, **Graphics** and **System**, press **Y** or click the picture to view
the scene at full size. Use up/down to select a picture adjustment, left/right to
change it and **X** to compare with the saved values. **B** returns to the list.
The thumbnail uses the current SDR frame when the surface supports transfer and
the formats support blitting. HDR and other surfaces still offer the full-screen
view. No game images are stored.

Under **Controls**, **ABXY layout** defaults to Switch positions (right A, bottom B, top X,
left Y). **Button labels** uses the labels SDL reports, which may belong to a virtual pad.
If a controller layer already swapped buttons, turn on **Swap A / B** or **Swap X / Y**
independently. The settings apply to the game and overlay after saving. They correspond
to `[pad] label_abxy`, `swap_ab` and `swap_xy` in `controls.ini`. Each defaults to `0`.
Explicit `[padmap]` bindings take precedence. Keyboard and scripted inputs are unchanged.

Under **System**, **Menu language** changes the settings page immediately. **Game text language**
uses the languages supported by the title. Save and restart the game for this choice to take effect.
It is stored as `[tweaks] language` in `controls.ini`. A fixed `[system] language` in `nxrt.ini`
or an `NXRT_SYSTEM_LANGUAGE` override locks this choice. Set the former to `auto`, remove the
override and restart to enable selection.

The F1 menu scales with the display and embeds subsets of Chill Duan Hei Song and Exo 2.
The HUD and software keyboard retain their own font selection. Normal builds need no
font downloads or additional Python packages. When adding translated text or binding
labels, regenerate the subsets using the [font sources](../THIRD_PARTY_NOTICES.md#settings-menu-fonts).

## Launch frame rate

Pass `--fps 30` to Arm64 setup with `--install-arm64` or `--prepare-cache` to save the original 30 Hz
game step and a 30 FPS cap in `launch.env`. Setup preserves this choice during cache preparation and
rebuilds. Use `--fps 60` to restore the default. For one session, use `xc2-play --fps 30` or
`xc2-play --fps 60`. The F1 **Frame limit** can lower the rate during play.

Without launch overrides, the matching `nxrt.ini` settings for 30 are `[xc2] fps = 0` and
`[nvn] present_interval_hz = 30`. A 60 Hz interval with `fps = 0` can run the game too fast.

## Reduced effects at native output

In the installed `nxrt.ini`, set `effects_quality = reduced` under `[upscale]` and restart the game.
At native 1080p an eligible 960×540 effect renders at 640×360, while the scene and output keep their configured
resolution. The lower resolution can soften particles and other effects. Set `effects_quality = full` to restore
their normal resolution.

## Who maintains what

The settings page came in from a community pull request (PR #27). It is ours to maintain now; the author stays a
contributor, not a dependency. The split that keeps it maintainable:

| layer | files | owner | notes |
|---|---|---|---|
| settings schema: defaults, parse, save, factory migrations | `play_types.h`, `play_config.cpp` | us | plain C++, no GUI involved |
| settings page: cards, layout, bilingual text | `play_ui.cpp`, `play_ui_about.cpp` | shared, upstream first | new or changed UI is offered to the author as a PR where practical |
| host: apply, window, present, input capture | `play.cpp`, `play_engine.cpp` | us | this layer predates the settings page |
| F1 rendering, typography and preview | `play_ui_style.cpp`, `play_ui.cpp`, `overlay.cpp`, `vk_renderer.cpp` | this fork | `settings_ui` exercises the headless Vulkan path |

## Adding a setting (the five steps)

1. **Default**: the field and its factory value in `play_types.h` (`Settings`, the matching section struct).
2. **Parse**: one branch in `apply_fixed()` in `play_config.cpp` — `if (k == "name") return set_bool(&s->section.name);`.
3. **Save**: one `kv("name", ...)` in the same file's writer.
4. **Card**: one `card_toggle` / `card_choice` / `card_slider_*` in `play_ui.cpp`, with a Chinese and an English label.
   Live settings call `set_*_live(host, ...)`; the rest wait for **Apply & Save**.
5. **Gate**: `python tools/ci/check_play_settings.py` — a key that is parsed but never written (or the reverse) fails
   here, which is exactly the failure that makes a menu silently forget a value.

If the setting changes a default that existing files already hold, add a factory change instead of silently changing the
constant: `kRuntimeFactoryChanges` in `play_config.cpp` plus `kRuntimeFactoryRev`, so an old `controls.ini` moves once
and a value the player picked stays. The F10 counter hotkey was fixed that way (revision 3, `F2` → `F10`).

If the setting is one the *runtime* must see too, it belongs in `nxrt.ini` as well: add the row to `config/keys.tsv`,
run `python tools/ci/config_table.py --emit`, and wire the play layer to it in `play.cpp` (see `upscale.mode`). Two files
holding the same concept is the one thing this design does not protect against; when it happens, say in both places which
one wins.

## Running the gates

```powershell
python tools/ci/check_invariants.py     # repository shape, no private paths and no game data
python tools/ci/check_links.py          # every relative link resolves
python tools/ci/config_table.py --check # nxrt.ini keys: documented, and every key the code reads is in the table
python tools/ci/check_play_settings.py  # controls.ini keys: read and written, never one side only
```

## When the page misbehaves

- **A setting does not stick**: run `check_play_settings.py`; if it passes, the card is not calling `apply`/`set_*_live`.
- **A key none of the cards show**: it is a leftover in `controls.ini`; the parser keeps accepting it (`ALLOW` in the gate).
- **The menu renders but the picture does not change**: check whether the setting only applies at the next start (the
  first four display options do — the game builds its render targets once), then look at `nxrt.log` for the value the
  runtime reports.
- **The overlay is missing entirely**: the game still runs; `--gfx window` plus editing the two files by hand is the way
  back in. The settings page is not a single point of failure.
