# Rook C Studio

Rook C Studio is a native C IDE for Linux. It is built with C, GTK 3 and GtkSourceView 4. It aims to make ordinary C projects comfortable to edit, build, run and debug without pulling in an Electron runtime.

## Features

### Editor

- File-type-aware syntax highlighting, line numbers, matching brackets and current-line highlighting
- Matching bracket highlighting
- Automatic indentation and configurable tab width
- Multiple tabs, tab reordering, close prompts and unsaved-change markers
- Open, save, Save As and Save All
- Find, replace and replace-all
- Go to line
- Optional formatting through `clang-format`
- Cursor position in the status bar

### Projects and builds

- Create a starter C project with a `CMakeLists.txt` and `src/main.c`
- Open a project folder and browse C source/header files
- Build a CMake project when a root `CMakeLists.txt` exists
- Build a Make project when a root `Makefile` exists
- Otherwise compile the project's `.c` files together
- Build an individual saved file when no project folder is open
- Compiler selection and build settings are saved per user
- C99, C11, C17 and C2x language modes
- Configurable optimization level and warning flags
- Compiler output is captured in the Output panel
- GCC/Clang diagnostics appear in Problems; double-click one to open its file and line

### Run and debug

- Run builds and then starts the resulting executable
- CMake targets are detected from a basic `add_executable(...)` declaration
- Make projects can declare `TARGET`, `BIN`, `BINARY` or `PROGRAM` in the Makefile; otherwise Rook asks which executable to run
- Programs run in the integrated terminal when VTE support is available, so interactive stdin works
- Debug launches GDB in the integrated terminal
- Stop interrupts the terminal's foreground process or stops an active build
- `clang-format` can format the current saved file

### Integrated terminal

Rook uses VTE when the `vte-2.91` development package is installed at build time. The terminal is interactive and starts in the home folder or currently opened project. When VTE is not found, Rook still builds, but the Terminal tab displays a note explaining how to enable it.

## Linux Mint / Ubuntu / Debian

Install dependencies:

```sh
sudo apt install build-essential cmake ninja-build pkg-config \
  libgtk-3-dev libgtksourceview-4-dev libvte-2.91-dev gdb clang-format
```

Build and run from the project directory:

```sh
./build.sh
./build/rook-c-studio
```

`build.sh` uses Ninja if it is installed, otherwise it uses CMake's default generator. It builds the app and runs the tests.

## Install with a desktop shortcut

```sh
./install.sh
```

The installer places the app in `~/.local`, adds it to the application menu and creates `Rook C Studio.desktop` in the configured Desktop folder (usually `~/Desktop`).

If Cinnamon marks the shortcut as untrusted, right-click it and choose **Allow Launching**.

To launch from a terminal:

```sh
~/.local/bin/rook-c-studio
```

To remove the app files and desktop shortcuts later, run `./uninstall.sh`. Your user settings are kept.

## Shortcuts

| Shortcut | Action |
| --- | --- |
| `Ctrl+N` | New file |
| `Ctrl+W` | Close current tab |
| `Ctrl+O` | Open file |
| `Ctrl+S` | Save |
| `Ctrl+Shift+S` | Save As |
| `Ctrl+H` | Find and replace |
| `Ctrl+G` | Go to line |
| `Ctrl+B` | Build project |
| `F5` | Build and run |
| `F6` | Build and start GDB |
| `Ctrl+Shift+F` | Format with clang-format |
| `Ctrl+,` | Build preferences |

## Project build behaviour

- **CMake project:** Rook runs `cmake -S <project> -B <project>/.rook-build`, then `cmake --build <project>/.rook-build --parallel`. It detects the first simple `add_executable(target ...)` declaration for Run. For more complex CMake setups, it asks you to choose the built executable if that guessed path is not present.
- **Make project:** Rook runs `make -C <project>`. It looks for a simple `TARGET`, `BIN`, `BINARY` or `PROGRAM` assignment to identify the output executable. Otherwise, choose the executable after building.
- **Plain C folder:** Rook compiles `.c` files found below the project folder into `.rook-build/rook-app`. Hidden folders, `.git`, tests, examples, build folders and `.rook-build` are skipped. This fallback is intended for small projects; use CMake or Make for custom libraries and complex build flags.
- **Single file:** When no project folder is open, Rook compiles the active saved `.c` file.

## Safety and limitations

C programs run with your normal Linux user permissions. Rook does not sandbox code. Only build and run source you trust.

This is a focused native IDE, not a byte-for-byte VS Code replacement. It currently does not include a full language server, source-level breakpoint UI, variable inspector or integrated graphical debugger. GDB is available through the terminal. The Makefile/CMake target detection is deliberately simple; complex projects should use their own build scripts and may require you to select the output binary manually.

## Build tests

```sh
ctest --test-dir build --output-on-failure
```
