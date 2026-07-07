# Minimal C++ File Manager (macOS)

Pure C++17. UI via Dear ImGui + GLFW + OpenGL3.

## Prerequisites

```bash
brew install glfw cmake
```

(Dear ImGui itself is fetched automatically by CMake from GitHub at
configure time -- no manual install needed.)

## Build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

## Run

```bash
./build/filemanager            # opens $HOME
./build/filemanager /some/dir  # opens a specific directory
```

## What it does

- Browse: double-click a folder to enter it, "Up" button to go up.
- Open: double-click a file to open it with its default macOS app (`open`).
- Rename: right-click an item -> Rename, edit inline, press Enter.
- Delete: right-click an item -> Delete. This is a **soft delete**: the
  item is moved into a `.trash` folder inside its own parent directory,
  not the real macOS Trash. See the comment above `delete_item()` in
  main.cpp for why (real Trash needs an Objective-C call, which would
  break the "pure C++" constraint) and how to swap in real Trash later
  via a tiny `.mm` shim if you want that.

## Known rough edges (bare-minimum exercise scope)

- No icons/thumbnails, no multi-select, no drag-and-drop, no keyboard
  navigation beyond what ImGui gives for free.
- Dotfiles and the `.trash` folder itself are hidden from the listing.
- Symlink loops aren't specially handled beyond what
  `std::filesystem::directory_iterator` already guards against.

## Next step: Bazel

Once this build is confirmed working on your machine, converting to
Bazel is straightforward: `glfw` becomes a `cc_import`/`local_repository`
pointed at the Homebrew-installed `.dylib` + headers (paths confirmed via
`brew --prefix glfw` on your actual machine), and ImGui becomes a
`cc_library` over an `http_archive` of the same GitHub tag pinned above,
instead of relying on the Bazel-unaware CMake `find_package`/
`FetchContent` flow. Happy to write that BUILD file once we've confirmed
the exact `brew --prefix glfw` path and CMake build succeed for you.
