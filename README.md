# Tinta Translate

Tinta Translate is a native Windows application written in C11. It sends
English or Chinese input to an OpenAI-compatible chat-completions endpoint and
renders the streamed Markdown response with the vendored Tinta Core control.

## Features

- Chinese paragraphs to English and English paragraphs to Simplified Chinese.
- Chinese or English word lookup with common meanings and five bilingual
  English usage examples.
- Deterministic application-side selection of Chinese/English term/text
  modes; task prompts are built into the executable.
- Streaming SSE responses with a Stop action. Thinking-model reasoning is
  rendered live, then replaced when the final content stream begins.
- Resizable history sidebar and input/output splitter.
- Owner-data ListView backed by an indexed UTF-8 JSONL history file.
- History search, single-item deletion, and clear-all confirmation.
- Registry-based LLM settings with a DPAPI-protected API key.
- System-DPI-aware Win32 UI; Per-Monitor V2 is intentionally not enabled.

The application does not read .env. The local .env file is ignored by Git and
is used only by the optional API smoke-test command shown below.

## Build

Clone the repository with its `tinta-core` submodule:

    git clone --recurse-submodules https://github.com/sdcb/tinta-translate.git

For an existing checkout, initialize or update the submodule after pulling:

    git submodule update --init

Open an x64 developer command prompt, or initialize the compiler in the
current shell.

cmd:

    call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"

PowerShell (`call` is a cmd builtin and is not available in pwsh):

    & "C:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\Tools\Launch-VsDevShell.ps1" -Arch amd64 -HostArch amd64 -SkipAutomaticLocation

Then configure and build with Visual Studio:

    cmake -S . -B build -G "Visual Studio 18 2026" -A x64
    cmake --build build --config Release --parallel
    ctest --test-dir build -C Release --output-on-failure

The standalone executable is:

    build\Release\tinta_translate.exe

Or configure and build with Ninja (`ninja.exe` must be on PATH). Ninja is
single-config, so the build type is set at configure time:

    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    cmake --build build --parallel
    ctest --test-dir build --output-on-failure

The standalone executable is:

    build\tinta_translate.exe

Or configure and build with MinGW-w64 + Ninja (using a UCRT `win32`-thread
toolchain, with MinGW `bin` and `ninja.exe` on PATH):

    cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_C_COMPILER=gcc -DCMAKE_RC_COMPILER=windres
    cmake --build build-mingw --parallel
    ctest --test-dir build-mingw --output-on-failure

To match the size-optimized LTO MinGW build produced by GitHub Actions:

    cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_C_COMPILER=gcc -DCMAKE_RC_COMPILER=windres -DCMAKE_AR=gcc-ar -DCMAKE_RANLIB=gcc-ranlib -DCMAKE_NM=gcc-nm -DCMAKE_C_FLAGS_MINSIZEREL="-Os -DNDEBUG -ffunction-sections -fdata-sections -flto=auto" -DCMAKE_EXE_LINKER_FLAGS_MINSIZEREL="-flto=auto -Wl,--gc-sections -Wl,--strip-all"
    cmake --build build-mingw --parallel
    ctest --test-dir build-mingw --output-on-failure

The standalone executable is:

    build-mingw\tinta_translate.exe

GitHub Actions uploads standalone MSVC Release executables named
`tinta-translate-msvc-x64.exe`, `tinta-translate-msvc-x86.exe`, and
`tinta-translate-msvc-arm64.exe`, plus size-optimized MinGW executables named
`tinta-translate-mingw-x64.exe` and `tinta-translate-mingw-x86.exe`. MSVC
builds use the dynamic MSVC runtime (`/MD`), so a current Microsoft Visual C++
Redistributable must be installed on the target system.

## Configuration and storage

On first launch, the application opens LLM Settings. The endpoint accepts
either a service root such as https://api.example.com or a complete
/chat/completions URL.

Settings contain only the endpoint, model, and API key. Translation prompts
are intentionally not configurable.

Settings are stored under:

    HKEY_CURRENT_USER\Software\Tinta\Translate

The API key is encrypted for the current Windows user with DPAPI. History is
stored as UTF-8 JSONL at:

    %LOCALAPPDATA%\TintaTranslate\history.jsonl

New records contain raw server token counters and measured request event
offsets for first output, first final content, and finish. Total tokens,
generation duration, and tokens per second are derived for display and are
not persisted.

## Optional live API smoke test

The smoke-test executable itself reads TT_TEST_URL, TT_TEST_MODEL, and
TT_TEST_API_KEY. A developer may populate those process variables from the
ignored .env file and run:

    build\Release\tinta_translate_api_smoke.exe "hello"

or, after a Ninja build:

    build\tinta_translate_api_smoke.exe "hello"

This test is not registered with CTest because it performs a billable external
request.

## Vendored code

- Tinta Core revision 781cdcbb470e86f901745e1b09f3d067c5294136,
  trimmed to the Markdown, streaming, theme, and Win32 rendering components.
- MD4C files required by Tinta Core.
- cJSON 1.7.19, limited to cJSON.c and cJSON.h.

See THIRD_PARTY_NOTICES.md and the license files inside vendor/.
