# cnote

PDF annotation app in C++20 with a Qt 6 Widgets frontend for Windows, Linux and
macOS.

The application is a Qt 6 Widgets frontend (`cnote`). The original Win32
frontend and its GDI/GDI+/DirectComposition code have been removed; the
model, codec and service layers are portable. `THIRD-PARTY-NOTICES.md`
inventories the licenses and lists the open release prerequisites.

`cnote` is built around fast pen input, simple page navigation, and a minimal UI. It opens PDFs, lets you annotate them with strokes and pasted images, saves native `.cnote` projects, and exports back to PDF.

## What It Does

- Open a PDF or start from a blank document.
- Draw, erase, select, move, and transform annotations.
- Copy, cut, and paste annotation objects; text retains rich formatting and rotation.
- Paste images from the clipboard onto pages.
- Save editable `.cnote` projects.
- Rotate pages with their PDF backgrounds; saved projects retain the rotated page dimensions on reopen.
- Export annotated pages as PDF.
- Customize palette, brush behavior, text size presets, auto-save, zoom presets, and shortcuts.
- Open linked views of a project with independent navigation and shared edits.

## Default page size

**Settings → Documents → Default Page Size** selects Letter Portrait, Letter
Landscape, Legal Portrait, A4 Portrait, A4 Landscape, or Tabloid Landscape.
A4 Portrait is the initial preset. New projects use it for their first page;
future blank pages follow the app preset, including pages added to imported
PDFs. Changing the preset updates future-page defaults in open windows, never
the dimensions of existing pages or imported PDF backgrounds.

In **New Page Settings**, choose a common size or custom dimensions and
**Apply to Future Pages** to override the app preset for that project. The
override persists in `.cnote` files and PDFs with embedded projects. **Reset
Defaults** restores the app preset to the draft; apply it to future pages to
save that choice for the project. Projects saved by older versions retain
their stored future-page sizes.

New saves use project format 16 to distinguish inherited and explicit page
sizes; older app versions cannot read these files.

## Linked Project Views

Choose **New view of this project** from the title menu to open another window
on the same project, including an unsaved project. Each view keeps its own page,
zoom, scroll, tool, and selection. Completed edits update all linked views.
Switching to another linked view commits an unfinished stroke, drag, text edit,
or equation edit before editing continues there.

Undo/redo belongs to the project: undo in either window reverses the latest
project edit. Saving updates the path and saved state in every view, and one
window coordinates autosave. Closing a view leaves the others open; closing the
last view uses the normal save behavior.

**New window** starts a separate blank project in the same app instance. Opening
an already-open file from that window joins its existing session. Choosing
**New** or opening another file detaches only that window from its old project.

Linked views currently work within one app instance. Separate executable or
Explorer launches do not join existing sessions. Window layouts are not restored
after restarting, and live interaction previews are not broadcast to other views.

## Window chrome

On Windows the window has **no native title bar**: the band across the top of
the client area is the application's own title bar. `QtMainWindow::nativeEvent`
answers `WM_NCCALCSIZE` with the whole window rectangle as client area (what the
removed Win32 frontend did) and `WM_NCACTIVATE` with `TRUE`, while the
`WS_OVERLAPPEDWINDOW` style is deliberately kept - that is what preserves the
DWM shadow, Aero snap, drag-to-move and double-click maximize/restore, the
edge/corner resize zones and the work-area clamp when maximizing.
`WM_NCHITTEST` supplies the DPI-scaled resize zones from the real frame metrics
and splits the band into a drag strip (`HTCAPTION`) and the clickable controls
(`HTCLIENT`), using the same hit test the band widget uses for its own mouse
routing (`ResolveWindowChromeHit`, `src/ui/WindowBehaviorQt.h`).

The band carries the title/file menu, the zoom indicator, undo/redo, the tool
buttons, the palette swatch and - where the native caption would have been - the
application's own minimize, maximize/restore (the glyph switches to the
reference two-square restore glyph while maximized) and close controls. Its
height is the reference 34 logical pixels, 39 while maximized with a 5-pixel top
inset and the caption cluster inset from the right edge by the native frame
width; the two pixels above the canvas show the window background, matching the
reference's clipped toolbar surface.

With **Auto-hide toolbar** enabled in Settings the entire band, window controls
included, animates away and comes back when the pointer reaches the top edge
(12 logical pixels normally, 22 while maximized) or enters the window anywhere
in the band's height; it hides again once the pointer moves below the band or
leaves the window. A canvas drag leaves it as it is. With the option disabled
the band is always visible. Linux and macOS keep their native
decorations, so the band there never draws the in-client window buttons.

## Default Controls

- `D` draw
- While drawing, hold the pen still for half a second before lifting to snap the stroke to a shape: line, one-stroke arrow (its shaft straight, curved into an arc, or bent at right angles like an elbow connector), curly brace (any direction, opening either way), circle, ellipse, triangle, or rectangle or square (any four-sided stroke snaps to one with right-angle corners). Strokes with more corners are not snapped to polygons. Near-level ellipses, rectangles, braces and elbow arrows snap level. The original stroke stays faded under the shape until you lift the pen, then fades out. A stroke that fits no shape stays as drawn, and movement after the snap doesn't change the shape. Hold `Shift` (before the snap or while still holding) to perfect the shape: ellipses become circles, and triangles become equilateral when nearly so, else right triangles
- Scratch out ink to erase it: scribble back and forth over strokes, text, equations or images (at least four quick passes with sharp turns). While the pen is down, whatever lies mostly under the scribble turns faded, like under the eraser; keep scribbling to catch what you missed, then lift the pen to erase it, and the scribble fades away. One undo brings it all back. A scribble over empty paper, or over less than half of anything, stays as drawn, and so does handwriting (rounded turns, loops). Turn it off with Settings > Drawing > "Scratch out ink to erase it"
- `E` erase
- `S` select
- `M` move
- With select or move, `Shift`+click adds or removes an object and `Shift`+drag adds the marquee's (or lasso's) objects to the selection, which stays on one page
- `H` pan
- `L` latex equation (edit source with live preview; type `\` for command suggestions, `Tab` or `Enter` completes the selected command, `Ctrl+Enter` commits)
- LaTeX editing auto-closes `{}`, `()`, and `[]`; completing `\frac` inserts both argument slots
- Text objects render inline `$...$` LaTeX (Pandoc rules: no space just inside the `$`, no digit right after the closing `$`, `\$` is a literal dollar, `$$` stays text), so prices like `$5 and $10` stay prose; the formula under the caret shows its source while editing, and `Ctrl+Z`/`Ctrl+Y` in the text editor undo typed text, never a formula rendering
- `Ctrl+Z` undo
- `Ctrl+Y` redo
- `Ctrl+O` open
- `Ctrl+S` save `.cnote`
- `Ctrl+B` toggle PDF sidebar; drag a page thumbnail to reorder pages (a line marks the drop gap, `Escape` cancels); `Shift`+click selects a range of pages to drag together
- Over the sidebar, `Ctrl+C` / `Ctrl+X` / `Delete` copy, cut and delete the selected pages (else the current page), `Ctrl+V` pastes them after; the right-click page menu does the same
- `Ctrl+W` quick popup: brush size for pen tools, text formatting for the Text tool and while editing text
- `Enter` inserts a new line while editing text
- `Ctrl+Enter` or `Escape` commits the active text or LaTeX edit (an emptied text is removed)
- `Ctrl+Q` toggle tool wheel
- `Ctrl+Mouse Wheel` zoom
- `PgUp` / `PgDn` previous / next page
- `Ctrl+Shift+D` dark pages (also in the title menu)

Shortcuts are editable in the settings window.

Settings > View > Theme colors the toolbar, sidebar, popups and menus: Dark (a neutral dark grey, the default),
OLED (pure black) or Light. Accent Color (the selection purple by default; Default restores it) highlights all
three and the canvas selection boxes. Picking a theme also resets the
canvas Color and Tint Color to the theme's.

Settings > View > Background sets what shows around the pages: Solid (the default), Transparent (the desktop
behind the window) or Acrylic (a blur of what is behind the window). Transparent needs Windows; Acrylic needs
Windows 11 22H2 or later, and Windows shows it only while the window is active.

Settings > View > Dark Pages shows PDF and blank pages dark without changing the document: white paper becomes the
Paper color and black ink the Ink color, other colors keep their hue with their lightness flipped, and a PDF's color
photos keep their own colors (a page-sized scan is recolored like text). The annotation palette is Auto (ink is
recolored like the page) or a saved palette whose colors replace the drawing palette slot by slot. Pages whose own
color is already dark, saved files and exported PDFs keep their stored colors.

## Target and layer structure

| Layer | Targets | Contents |
|---|---|---|
| Model | `cnote_model` | `Document`, history values and the history reducer. Standard C++20 only: no Qt, no OS headers. |
| Services | `cnote_services` (`microtex_qt`, `tinyxml2`) | Text layout (`QTextDocument`), page renderer, PDF import/export, settings store and key bindings, selection clipboard codec, chrome geometry, interaction routing, resource lookup, MicroTeX with the Qt backend, handwritten-math recognition (ncnn, `src/recognition`). Qt Core/Gui (plus PDFium, ncnn, MicroTeX, tinyxml2) - no Qt Widgets, no native window handles. |
| UI | `cnote_ui` | Toolbar/sidebar chrome widgets, settings and new-page dialogs, the Windows precision-touchpad adapter, the canvas widget and the per-view controller. Depends on the services and Qt Widgets. |
| Executable | `cnote` | `QApplication` startup, session/window orchestration, deployment metadata. |

## Build the Qt application

Requirements:

- CMake 3.25+, Ninja, a C++20 compiler
- Qt **6.11.2** (Core, Gui, Widgets) for the target platform
- PDFium **148.0.7749.0** matching the target platform and architecture
- ncnn **20261020**, a static SDK for the target platform (handwritten-math recognition)

`CNOTE_PDFIUM_ROOT` must point at one complete PDFium SDK root: a directory with
`PDFiumConfig.cmake`, `VERSION`, `include/` and the matching runtime library
(`bin/pdfium.dll`, `lib/libpdfium.so`, `lib/libpdfium.dylib`). Configure fails
when the version, binary format, architecture, headers, runtime or compiler do
not match. On Windows the MinGW kit's import library is used when supplied;
otherwise `gendef`/`dlltool` generate one under the build directory (never in the
source tree).

`CNOTE_NCNN_ROOT` must point at an ncnn install tree: `include/ncnn`, the static
`lib/libncnn.a` and `lib/cmake/ncnn`. It defaults to the vendored Windows MinGW
build in `third_party/ncnn` (how it was built: `third_party/ncnn/README.md`); on
Linux use ncnn's official `ncnn-20261020-ubuntu-2404.zip` release archive, as CI
does. Configure fails when the SDK's version is not 20261020. On MinGW the
recognizer links GCC's OpenMP runtime statically, so it adds no DLL. The
recognizer's model is not part of the build: see "Test".

Windows x64, MinGW 13.1 from the Qt kit (verified locally):

```powershell
$qt = "C:/Qt/6.11.2/mingw_64"            # or the SDK location
$pdfium = "C:/pdfium-148.0.7749.0/pdfium-win-x64"
cmake -S . -B build-qt -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER="$qt/../../Tools/mingw1310_64/bin/g++.exe" `
  -DCMAKE_PREFIX_PATH="$qt" `
  -DCNOTE_PDFIUM_ROOT="$pdfium"
cmake --build build-qt
```

Linux x64 with GCC (verified locally under Ubuntu 24.04 / WSL):

```bash
cmake -S . -B build-qt -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH=/opt/Qt/6.11.2/gcc_64 \
  -DCNOTE_PDFIUM_ROOT="$HOME/pdfium-148.0.7749.0" \
  -DCNOTE_NCNN_ROOT="$HOME/ncnn-20261020-ubuntu-2404"
cmake --build build-qt
```

macOS uses the same two commands with `-DCMAKE_PREFIX_PATH=<qt>/clang_64`,
`-DCMAKE_OSX_ARCHITECTURES=arm64` (or `x86_64`), the matching
`pdfium-mac-<arch>` SDK and an ncnn macOS SDK. **The macOS build has not been
executed** - see the release status below.

### Presets

`CMakePresets.json` wraps the commands above. Set `CNOTE_QT` to the Qt kit
(e.g. `C:/Qt/6.11.2/mingw_64`) and, on Windows, `CNOTE_CXX` to the kit's
compiler (e.g. `C:/Qt/Tools/mingw1310_64/bin/g++.exe`); PDFium and ncnn default
to the vendored `third_party/pdfium` and `third_party/ncnn`.

| Preset | Build dir | What |
| --- | --- | --- |
| `dev` | `build-dev/` | Shared project libraries and [ccache](https://ccache.dev): about 90 MB instead of about 250 MB, and a fresh worktree reuses cached objects. For development and tests only; `cmake --install` refuses it. |
| `release` | `build-release/` | Static, the configuration CI and packages use. |

```bash
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
```

Use `cmake --build --preset dev` rather than `cmake --build build-dev`: the
build preset sets `CCACHE_BASEDIR`, which lets worktrees share cache entries.
QObject classes in `cnote_ui` that declare signals need `CNOTE_UI_EXPORT`
(`#include "cnote_ui_export.h"`), or connecting to them from a test fails with
"signal not found" in the shared build.

## Test

The suite needs no display and never puts a window on screen, so it runs
unattended next to other work. Every Qt test selects its own platform through
its CTest `ENVIRONMENT` properties: offscreen everywhere except the Windows
tests that need the native platform, which either create no window at all or
keep theirs off screen. A plain `ctest` works after configure - do not force
`QT_QPA_PLATFORM` globally, because the offscreen plugin's placeholder font
metrics break the Windows font tests.

`ctest --preset dev` runs four tests at a time. Tests may run in parallel and
two worktrees may test on one machine, so every test builds its fixtures in a
per-invocation directory under the system temp directory. State that cannot be
partitioned is serialized with CTest properties: the real clipboard
(`RESOURCE_LOCK clipboard`), the native window/foreground tests
(`RESOURCE_LOCK native_window`), and the animation-sampling `input_feel_*`
runs (`RUN_SERIAL`). Add the matching property to a new test that touches one
of those instead of relying on timing:

```bash
# model/codec tests, no display
ctest --test-dir build-qt -R '^(xpress_codec|session_manager_qt|interaction_router_qt|eraser_trail|shape_recognition|scratch_out|precision_input_router_qt|math_detokenizer|math_ink_input|math_recognizer_model)$' --output-on-failure
# everything else (offscreen, or the native platform where a test requires it)
ctest --test-dir build-qt -E '^(xpress_codec|session_manager_qt|interaction_router_qt|eraser_trail|shape_recognition|scratch_out|precision_input_router_qt|math_detokenizer|math_ink_input|math_recognizer_model)$' --output-on-failure
```

The headless set is `xpress_codec`, `shape_recognition`, `scratch_out` and the
`math_*` tests (pure C++, or Qt image drawing without an application object),
`session_manager_qt` (`QCoreApplication` only), `interaction_router_qt`,
`eraser_trail` and `precision_input_router_qt` (no Qt application object).
`shape_recognition` fits synthetic hand-drawn strokes over many fixed seeds;
`scratch_out` tells scribbled scratch-outs from handwriting and shapes the same way.
`math_detokenizer` and `math_ink_input` cover the handwritten-math recognizer's
token decoding and the image it is shown. `math_recognizer_model` runs the real
model and is skipped unless `CNOTE_MODELS` names the shared model folder: a
directory outside every worktree holding `texteller-ncnn/` (the converted
TexTeller model and its `tokenizer.json`, about 350 MB). Keep one copy per
machine and point `CNOTE_MODELS` at it; never copy it into a worktree or a
build directory.
On Windows the suite has 54 tests; Linux and macOS have 52 because `precision_touchpad_qt` and
`window_chrome_native_qt` are Windows-only. On Windows, `selection_clipboard_qt`
(real clipboard bridge), `layout_parity_qt` and `font_fallback_qt` (real font
metrics) run on the native platform with a `QGuiApplication` and no window;
`layout_parity_qt` compares the Qt chrome geometry against the frozen
reference table captured from the removed Win32 frontend.
`shortcut_routing_qt` includes a selected rich-text object's Ctrl+C/Ctrl+V
round trip through the window, preserving Unicode, formatting, dimensions and
rotation, with undo/redo. `selection_clipboard_qt` also checks mixed-object
round trips and reading legacy CTS8 data into the current CTSB format.
`rotated_pdf_persistence_qt` checks unrotated, clockwise and counterclockwise
PDF-backed pages through native-project and embedded-PDF save/reopen paths,
including page dimensions and pixel-identical background rendering.
`inline_math_editor_qt` (and its `_dpr15` run at device pixel ratio 1.5)
types into the text editor and checks formula rendering around the caret,
source-level undo/redo, source copy, price text, and that the editor is
pixel-identical to the committed render.
`default_page_size_qt` checks app-preset inheritance across windows and new
projects, imported-PDF page creation, saved project overrides, and legacy
project defaults.
`window_chrome_qt` covers the borderless window chrome offscreen (band
geometry under the native frame inset, the maximize/restore glyph, the
auto-hide band state machine and the caption-button intents).
`window_chrome_native_qt` drives its native half on Windows through the real
window procedure of a window kept off screen: `WM_NCCALCSIZE`,
`WM_NCACTIVATE`, the `WM_NCHITTEST` codes for the caption buttons, band, canvas
and frame edges, the caption-button press/cancel/release cycle, and the
auto-hide input (entering through the band, leaving through the client area
or the non-client band, a canvas drag reaching the reveal strip).
Maximize/minimize through the buttons and the maximized hit test would need a
visible window; `window_chrome_qt` covers the maximized arithmetic.
`capture_cli_qt` runs `cnote --script` end to end (see "Headless runs") and
asserts that no window of the process becomes visible or takes the
foreground, that scripted input draws, opens the quick-size popup and the
title menu, that `--scale` sets the capture's pixel size, that the startup
document stays unchanged, and that script errors name their line.
`headless_failures_qt` asserts that a headless run's crash (invalid memory
access, `abort`, `qFatal`, uncaught exception) and Qt warnings come back on
stderr with the documented exit code, without a window or a dialog.
`canvas_geometry_dpr1_qt` and `canvas_geometry_dpr175_qt` run the same binary
offscreen at `QT_SCALE_FACTOR` 1.0 and 1.75, asserting widget/page mapping,
committed stroke page coordinates, preview-vs-committed pixels and the
zoom-session snapshot scale at zooms 0.5/1.0/2.0.  `input_feel_qt` and
`input_feel_dpr175_qt` run the same binary at both scale factors for the
precision-scroll router and the configured draw cursor; and
`quick_popup_placement_qt`/`quick_popup_placement_dpr175_qt` drive the real
window offscreen to assert the Ctrl+W quick-size popup anchors at the cursor
(with the reference's out-of-canvas fallback and edge clamping) at both scale
factors.

## Windows precision-touchpad header

The Qt MinGW 13.1 kit does not ship `interactioncontext.h` or a MinGW
`ninput` import library. Windows builds use the unmodified public-domain
header from
`mingw-w64/mingw-w64` commit `058bc941cb6b3a93fd00783827841536bc45ce58`
(SHA-256
`25f728091bc5baf7cdba2f86dc110a5649fdf59ccc3402fe2e2c3f13f7f3c252`),
kept under `third_party/mingw-w64/include` with its upstream
`DISCLAIMER.PD`. The precision-touchpad adapter adds that include path only
for its Windows target and dynamically loads the documented `ninput.dll`
APIs, including the Windows 11 ordinal-2507 pointer-frame API; it does not
link or redistribute Windows system binaries.

Each window's application-wide native filter handles only messages whose
`MSG::hwnd` matches that window. Overlapping background windows cannot claim
another window's precision pan/pinch frames or arm duplicate-wheel suppression
for them; Windows retains responsibility for choosing the input target.
`precision_touchpad_qt` exercises two overlapping windows and foreign/thread
pointer-message pass-through. These synthetic messages do not contain real
touchpad history; physical multi-window gesture routing still needs a device
check.

## Package

The application installs and packages through Qt's CMake deploy API
(`qt_generate_deploy_app_script` + CPack); `cnote` is the only product
target.

```bash
cmake --build build-qt --target cnote      # add -DCMAKE_CXX_COMPILER=... on Windows
cmake --install build-qt --prefix stage
cpack --config build-qt/CPackConfig.cmake -B dist
```

CPack produces `cnote-<version>-Windows-x64.zip`, a relocatable
`cnote-<version>-Linux-x64.tar.gz` (extract anywhere; the executable and
plugins carry `$ORIGIN`-relative RPATHs), and a `DragNDrop` disk image on macOS.
The macOS configuration is present but unverified: no macOS machine is
available. CPack writes a `.sha256` checksum next to each artifact.

Each package carries the MicroTeX `latex-res` tree beside the executable
(`Contents/Resources` inside a macOS bundle), PDFium, the Qt libraries and
platform/image plugins, and - on Windows - the MinGW compiler runtime. The
application resolves `latex-res` relative to its installed location through
`cnote::platform::LatexResourceDir()`, not the working directory. The verified
Windows ZIP contains 13 files under `bin/` (`cnote.exe`, `qt.conf`,
`Qt6Core/Gui/Widgets/Network/Svg.dll`, `opengl32sw.dll`, `D3Dcompiler_47.dll`,
`pdfium.dll`, the MinGW runtime DLLs), a 36-file `latex-res` tree, 11 plugin
files under 7 plugin directories, 33 translation files and 25 license files.
The verified Linux TGZ contains `bin/cnote`, `bin/qt.conf`, the same 36-file
`latex-res` tree, 33 libraries under `lib/`, 39 plugin files under 13 plugin
directories, 32 translation files and 25 license files.

Every package stages `share/licenses/cnote/` with `THIRD-PARTY-NOTICES.md`
and the license texts of the redistributed components: MicroTeX (MIT plus the
font licenses), tinyxml2 (zlib), PDFium (BSD-3-Clause plus its bundled
licenses), ncnn (BSD-3-Clause, plus glslang's license for the Linux build) and
the MinGW-w64 public-domain disclaimer. The MicroTeX font
licenses also ride inside `latex-res/fonts/licences/`. The Qt LGPL v3 text is
taken from the deployed Qt installation when it ships one; the kits used here
do not, so it must be supplied before publishing (see
`THIRD-PARTY-NOTICES.md`, "Open prerequisites").

Verify a package before shipping it:

```text
cmake -DARTIFACT=<zip|tgz|install-directory> -DPLATFORM=windows|linux|macos \
  -DFIXTURE=tools/fixtures/blank.cnote \
  -DDEVELOPER_PREFIX=<build-machine SDK path> -DWORK_DIR=<scratch-directory> \
  [-DQT_QPA_PLATFORM=offscreen] -P tools/verify-package.cmake
```

The check fails loudly on any missing runtime piece. It asserts the Qt
libraries, platform/image plugins, PDFium, the MicroTeX resources (marker file
and fonts) and the Windows compiler runtime are present, that the executable and
`qt.conf` embed no build-machine path, and then launches the packaged
application from an unrelated working directory with a sanitized environment
(`--self-check=<fixture>`), requiring it to resolve its resources and open the
project. It is invoked this way by `.github/workflows/package.yml`.

## Run

From the build tree (Qt application) - the build stages Qt's platform,
image-format and style plugins beside the executable, so no environment
variables are needed:

```powershell
.\build\cnote.exe path\to\document.pdf
```

```bash
./build/cnote path/to/document.pdf
```

From a package, run `bin/cnote.exe` (Windows) or extract the TGZ anywhere and
run `bin/cnote` - resources and plugins are resolved relative to the
executable, so the working directory does not matter and no environment
variables are needed.

The Windows executable is a GUI-subsystem application, so a double-click from
Explorer or the Start menu opens the window without a console window, and
launching it from a shell returns the prompt immediately.  `--self-check`
diagnostics still reach stdout/stderr whenever those handles are redirected
(a shell or `tools/verify-package.cmake`), and the process attaches to a
parent console when one exists without ever allocating a new one.  DPI
awareness is deliberately not declared in `src/cnote.manifest`: Qt applies its
default PerMonitorV2 context at startup.

## Headless runs

`--capture` and `--script` run the real application with no window on screen,
drive it with scripted input and save what it shows as PNG. They are meant for
agents and unattended checks: a run never shows a window, never takes the
keyboard focus or the foreground, never moves the user's cursor, and works
while someone uses the same desktop.

```bash
./build-dev/cnote.exe --capture=out.png path/to/document.cnote
./build-dev/cnote.exe --script=steps.txt --size=1200x800 --scale=1.75 path/to/document.pdf
```

PowerShell does not wait for a GUI-subsystem program (the exit code is then
meaningless), so pipe it: `.\build-dev\cnote.exe --capture=out.png | Out-Host`.

- `--capture=<png>` saves the window after the script (or right after startup).
- `--script=<file>` runs one step per line; `capture PATH` steps save
  intermediate images. A run needs at least one capture.
- `--size=WxH` sets the window's logical client size (default 1400x960);
  `--scale=S` fixes the device pixel ratio (default 1) whatever the monitor's
  own scaling. A capture is `W*S` x `H*S` pixels. The view still follows the
  primary monitor like the app does - 100% zoom fits the page to the
  monitor's work-area width in logical pixels - so page scale differs between
  monitors and scales.
- The run uses a scratch settings directory (defaults, nothing persisted) and
  a copy of the startup file, so scripts may edit and save freely: the user's
  settings and documents are never touched. File dialogs answer "cancel"
  and message boxes are logged to stderr.
- Failures are reported to the caller, never on the desktop: Qt warnings go
  to stderr, and a crash prints `capture: crashed: <reason>` and exits with
  code 5 instead of opening a crash-reporter, runtime or system error dialog
  (`src/shell/HeadlessFailures.h`; `--self-check` runs the same way).
- Exit codes: 0 done, 2 bad arguments or script (the message names the line),
  3 the startup file does not open, 4 a capture cannot be written, 5 the run
  crashed.

Script steps; coordinates are logical pixels in the main window's client
area, the space of a capture at `--scale=1`:

```text
# comment
size W H                          resize the window
wait MS                           let timers and animations run
move X Y                          move the pointer (hover)
click X Y [BUTTON] [MODS]         press and release; BUTTON left|right|middle
doubleclick X Y [BUTTON] [MODS]
press X Y [BUTTON] [MODS]         press and hold; `move` steps then drag
release X Y [BUTTON] [MODS]
drag X1 Y1 X2 Y2 [STEPS] [BUTTON] [MODS]   press, STEPS moves (16), release
wheel X Y NOTCHES [MODS]          positive scrolls up
key SEQUENCE                      Ctrl+W, Escape, Ctrl+Shift+S, "Ctrl+K, Ctrl+C"
type TEXT                         the rest of the line, as typed characters
capture PATH                      the window plus open menus, popups and dialogs
```

`MODS` is `ctrl`, `shift`, `alt` or `meta` joined with `+`. Example: draw a
stroke and show the quick-size popup at the pointer.

```text
drag 300 300 700 500
move 500 400
key Ctrl+W
wait 100
capture popup.png
```

How it works (`src/shell/CaptureDriver.h`): on Windows and macOS the app stays
on the native platform - real fonts, DPI handling and native window handles -
and every top-level widget gets `Qt::WA_DontShowOnScreen` before it is shown,
so its native window exists but is never mapped. Linux uses the offscreen
platform, which has the real fonts there. Input enters through
`QWindowSystemInterface` like platform input (shortcuts, focus, popups,
dialogs on top of the window), and UI that anchors to the cursor reads the
script's pointer (`src/ui/PointerPositionQt.h`). Limits: captures show client
areas only (a dialog has no native title bar in the image), a click outside an
open menu closes it without also reaching the window below, copy/paste use
the real system clipboard, and the macOS path has not been run yet.

## Release status

Verified locally (Windows MinGW 13.1 and WSL Ubuntu 24.04): configure, build,
the full CTest set (28 tests on Windows, 27 on Linux), `cmake --install`,
CPack ZIP/TGZ, and `tools/verify-package.cmake` (25/25 checks on the ZIP,
24/24 on the TGZ, including launching the packaged application headless).

Not verified, and not claimed as release-ready:

- **macOS build, bundle, signing and notarization** - no macOS machine is
  available; the DMG path is configured only.
- **macOS in CI** - `.github/workflows/ci.yml` runs on GitHub-hosted Windows
  (static build) and Linux runners on every pull request; macOS is not a
  release target and has no CI job.
- **Physical input hardware** - pen/tablet behaviour, pressure, and the Windows
  precision-touchpad adapter on real hardware.
- **Multi-monitor and mixed-DPI transitions**, IME/accessibility behaviour, and
  real-desktop rendering performance.
- **Qt LGPL distribution obligations** - dynamic linking is the selected route
  but the legal/distribution review has not happened (see
  `THIRD-PARTY-NOTICES.md`).
- **No project-level license** - the repository has no `LICENSE`/`COPYING`
  for cnote itself; the product's own license is undecided.

## Notes

- `.cnote` is the native project format for editable work; v14 files written
  by the former Win32 application stay readable, and new files remain v14 so
  they stay readable by it.
- Auto-save applies to saved `.cnote` documents and follows the settings
  interval (0 turns it off). The interval is the maximum age of unsaved edits,
  so continuous editing does not defer it; a deadline reached mid-interaction
  runs as soon as the interaction ends. Saves run on a background writer - the
  window stays responsive while the project is serialized and its destination
  replaced atomically - and closing the last view waits for a write that is
  already in flight. A failed auto-save is reported once per failure streak
  while retries continue at the interval; a failure completing mid-interaction
  is held until the interaction ends (and dropped if a write succeeds first).
- The product UI is Qt 6 Widgets (Core/Gui/Widgets, dynamically linked). The
  Win32/GDI/GDI+ frontend is deleted; the only remaining raw Win32 code is
  the precision-touchpad adapter, which loads `ninput.dll` dynamically.
