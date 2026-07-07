// main.cpp
//
// Minimal native file manager, pure C++.
//
// UI:      Dear ImGui (immediate-mode, no separate UI description files,
//          no code generation, trivial to build).
// Window:  GLFW (cross-platform windowing/input).
// Render:  OpenGL 3 (via GLFW's context + ImGui's OpenGL3 backend).
// Files:   std::filesystem (C++17), no platform-specific file APIs.
//
// Features implemented:
//   - Browse directories (double-click folder to enter, ".." to go up)
//   - Open files with the OS default application
//   - Rename files/folders (in-place text edit)
//   - Delete files/folders (soft-delete: moved to a local ".trash" folder
//     next to the item, NOT the real macOS Trash -- see delete_item() below
//     for why, and how to swap in real Trash behavior later.)
//
// This file intentionally has no Objective-C++ (.mm) code, so it can be
// linked as a plain C++ target. Opening files still needs to shell out to
// the OS (there is no portable pure-C++ way to ask the OS "open this file
// with its default app"), so we use a minimal, argument-vector spawn (not
// system()/sprintf'd shell strings) to avoid shell-injection issues.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

#include "imgui.h"
#include "backends/imgui_impl_glfw.h"
#include "backends/imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

// Launches a program with argv, does not block the UI thread waiting
// forever (we just fire-and-forget; we don't need the exit code).
// Using posix_spawn instead of system() avoids building a shell command
// string (and therefore avoids shell-injection concerns from filenames
// containing quotes, `$()`, etc).
static void spawn_detached(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], nullptr, nullptr, argv.data(), environ);
    if (rc != 0) {
        std::fprintf(stderr, "Failed to spawn '%s': %s\n", argv[0], std::strerror(rc));
        return;
    }
    // Don't wait for it -- opening a file should not block the file
    // manager. The child is reparented to init/launchd on exit.
}

// Open a path with the OS's default application handler.
static void open_with_default_app(const fs::path& path) {
#if defined(__APPLE__)
    spawn_detached({"/usr/bin/open", path.string()});
#elif defined(__linux__)
    spawn_detached({"/usr/bin/xdg-open", path.string()});
#else
    // Not implemented for other platforms in this minimal exercise.
    std::fprintf(stderr, "Opening files not implemented on this platform.\n");
#endif
}

// Soft-delete: move the item into a ".trash" directory alongside it,
// rather than permanently removing it.
//
// Why not real Trash? macOS's real Trash is exposed via
// NSFileManager.trashItemAtURL, which is an Objective-C API -- using it
// natively requires an Objective-C++ (.mm) file and linking AppKit /
// Foundation. Since this file is meant to be pure C++, we implement a
// simple, reversible local alternative instead. If you want real Finder
// Trash integration later, the cleanest option is a tiny .mm shim exposing
// a single C function like `bool trash_item(const char* path)` that this
// file can declare `extern "C"` and call -- everything else stays the same.
static bool delete_item(const fs::path& path, std::string& error_out) {
    std::error_code ec;
    fs::path trash_dir = path.parent_path() / ".trash";
    fs::create_directories(trash_dir, ec);
    if (ec) {
        error_out = "Could not create .trash directory: " + ec.message();
        return false;
    }

    fs::path dest = trash_dir / path.filename();
    // Avoid clobbering an existing trashed item with the same name.
    int suffix = 1;
    while (fs::exists(dest)) {
        dest = trash_dir / (path.stem().string() + "_" + std::to_string(suffix++) +
                             path.extension().string());
    }

    fs::rename(path, dest, ec);
    if (ec) {
        error_out = "Could not move to trash: " + ec.message();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Directory entry model
// ---------------------------------------------------------------------------

struct Entry {
    std::string name;
    fs::path full_path;
    bool is_directory = false;
    uintmax_t size_bytes = 0;
};

static std::string human_size(uintmax_t bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = static_cast<double>(bytes);
    int unit = 0;
    while (size >= 1024.0 && unit < 4) {
        size /= 1024.0;
        ++unit;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.1f %s", size, units[unit]);
    return buf;
}

static std::vector<Entry> list_directory(const fs::path& dir, std::string& error_out) {
    std::vector<Entry> entries;
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        error_out = "Could not list directory: " + ec.message();
        return entries;
    }
    for (const auto& de : it) {
        // Hide our own trash bookkeeping directory and dotfiles for a
        // cleaner "bare minimum" view.
        std::string name = de.path().filename().string();
        if (name.empty() || name[0] == '.') continue;

        Entry e;
        e.name = name;
        e.full_path = de.path();
        std::error_code ec2;
        e.is_directory = de.is_directory(ec2);
        if (!e.is_directory) {
            e.size_bytes = de.file_size(ec2);
        }
        entries.push_back(std::move(e));
    }

    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        if (a.is_directory != b.is_directory) return a.is_directory > b.is_directory;
        return a.name < b.name;
    });
    return entries;
}

// ---------------------------------------------------------------------------
// Application state
// ---------------------------------------------------------------------------

struct AppState {
    fs::path current_dir;
    std::vector<Entry> entries;
    std::string status_message;

    int selected_index = -1;

    // Rename state
    bool renaming = false;
    int rename_index = -1;
    std::array<char, 512> rename_buffer{};

    void refresh() {
        std::string err;
        entries = list_directory(current_dir, err);
        status_message = err.empty() ? ("" ) : err;
        if (selected_index >= static_cast<int>(entries.size())) selected_index = -1;
    }

    void navigate_to(const fs::path& dir) {
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(dir, ec);
        if (ec) {
            status_message = "Cannot navigate: " + ec.message();
            return;
        }
        current_dir = canonical;
        selected_index = -1;
        renaming = false;
        refresh();
    }

    void navigate_up() {
        if (current_dir.has_parent_path() && current_dir != current_dir.root_path()) {
            navigate_to(current_dir.parent_path());
        }
    }

    void begin_rename(int index) {
        renaming = true;
        rename_index = index;
        rename_buffer.fill(0);
        std::snprintf(rename_buffer.data(), rename_buffer.size(), "%s",
                      entries[index].name.c_str());
    }

    void commit_rename() {
        if (rename_index < 0 || rename_index >= static_cast<int>(entries.size())) {
            renaming = false;
            return;
        }
        const Entry& e = entries[rename_index];
        std::string new_name = rename_buffer.data();
        if (new_name.empty() || new_name == e.name) {
            renaming = false;
            return;
        }
        fs::path new_path = e.full_path.parent_path() / new_name;
        std::error_code ec;
        fs::rename(e.full_path, new_path, ec);
        if (ec) {
            status_message = "Rename failed: " + ec.message();
        } else {
            status_message.clear();
        }
        renaming = false;
        refresh();
    }
};

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

static void draw_ui(AppState& state) {
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);

    ImGui::Begin("File Manager", nullptr,
                  ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar);

    // --- Toolbar: up button + current path ---
    if (ImGui::Button("Up")) {
        state.navigate_up();
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(state.current_dir.string().c_str());

    ImGui::Separator();

    if (!state.status_message.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", state.status_message.c_str());
        ImGui::Separator();
    }

    // --- File list ---
    if (ImGui::BeginTable("entries", 2,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                              ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetContentRegionAvail().y - 40))) {
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableHeadersRow();

        for (int i = 0; i < static_cast<int>(state.entries.size()); ++i) {
            Entry& e = state.entries[i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);

            std::string label = (e.is_directory ? "[DIR] " : "      ") + e.name;

            if (state.renaming && state.rename_index == i) {
                ImGui::SetNextItemWidth(-1);
                if (ImGui::InputText("##rename", state.rename_buffer.data(),
                                     state.rename_buffer.size(),
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
                    state.commit_rename();
                }
                if (ImGui::IsItemDeactivated() && !ImGui::IsItemDeactivatedAfterEdit()) {
                    // Clicked away without pressing enter: keep it simple
                    // and just commit whatever's in the box.
                    state.commit_rename();
                }
            } else {
                bool selected = (state.selected_index == i);
                if (ImGui::Selectable(label.c_str(), selected,
                                      ImGuiSelectableFlags_SpanAllColumns |
                                          ImGuiSelectableFlags_AllowDoubleClick)) {
                    state.selected_index = i;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                        if (e.is_directory) {
                            state.navigate_to(e.full_path);
                            ImGui::EndTable();
                            ImGui::End();
                            return;  // entries vector just got invalidated
                        } else {
                            open_with_default_app(e.full_path);
                        }
                    }
                }
                if (ImGui::BeginPopupContextItem()) {
                    state.selected_index = i;
                    if (ImGui::MenuItem("Open")) {
                        if (e.is_directory) {
                            state.navigate_to(e.full_path);
                        } else {
                            open_with_default_app(e.full_path);
                        }
                    }
                    if (ImGui::MenuItem("Rename")) {
                        state.begin_rename(i);
                    }
                    if (ImGui::MenuItem("Delete")) {
                        std::string err;
                        if (!delete_item(e.full_path, err)) {
                            state.status_message = err;
                        }
                        state.refresh();
                        ImGui::EndPopup();
                        ImGui::EndTable();
                        ImGui::End();
                        return;  // entries vector just got invalidated
                    }
                    ImGui::EndPopup();
                }
            }

            ImGui::TableSetColumnIndex(1);
            if (!e.is_directory) {
                ImGui::TextUnformatted(human_size(e.size_bytes).c_str());
            }
        }
        ImGui::EndTable();
    }

    ImGui::Separator();
    ImGui::TextDisabled(
        "Double-click: open folder / launch file.  Right-click: rename or delete "
        "(soft-delete to ./.trash).");

    ImGui::End();
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void glfw_error_callback(int error, const char* description) {
    std::fprintf(stderr, "GLFW error %d: %s\n", error, description);
}

int main(int argc, char** argv) {
    glfwSetErrorCallback(glfw_error_callback);
    if (!glfwInit()) {
        std::fprintf(stderr, "Failed to initialize GLFW\n");
        return 1;
    }

#if defined(__APPLE__)
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
    const char* glsl_version = "#version 150";
#else
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
    const char* glsl_version = "#version 130";
#endif

    GLFWwindow* window = glfwCreateWindow(1000, 650, "File Manager", nullptr, nullptr);
    if (!window) {
        std::fprintf(stderr, "Failed to create GLFW window\n");
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    (void)io;

    ImGui::StyleColorsDark();

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl_version);

    AppState state;
    // Start in the directory passed on the command line, or $HOME, or cwd.
    if (argc > 1) {
        state.navigate_to(fs::path(argv[1]));
    } else if (const char* home = std::getenv("HOME")) {
        state.navigate_to(fs::path(home));
    } else {
        state.navigate_to(fs::current_path());
    }

    while (!glfwWindowShouldClose(window)) {
        glfwPollEvents();

        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        draw_ui(state);

        ImGui::Render();
        int display_w, display_h;
        glfwGetFramebufferSize(window, &display_w, &display_h);
        glViewport(0, 0, display_w, display_h);
        glClearColor(0.12f, 0.12f, 0.13f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

        glfwSwapBuffers(window);
    }

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}
