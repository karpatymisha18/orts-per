#pragma once

// The Russian texts kept apart from text.cpp's table, merged into it.

#include <span>

namespace openrts::ui {

struct TextPair {
    const char* english;
    const char* russian;
};

// The server's messages and its log (text_server.cpp).
[[nodiscard]] std::span<const TextPair> server_texts();
// The server console's answers (text_console.cpp).
[[nodiscard]] std::span<const TextPair> console_texts();
// The game's log, its console (Ctrl+F2) and openrts.log, by the parts of
// the code that write it (2026-12-03): the train and its DLLs
// (text_log_train.cpp), the network (text_log_net.cpp), the window and
// the start (text_log_window.cpp), the scene, the activity, the renderer
// (text_log_scene.cpp).
[[nodiscard]] std::span<const TextPair> log_train_texts();
[[nodiscard]] std::span<const TextPair> log_net_texts();
[[nodiscard]] std::span<const TextPair> log_window_texts();
[[nodiscard]] std::span<const TextPair> log_scene_texts();
// The described types' labels and units (reflect::Meta; text_fields.cpp).
[[nodiscard]] std::span<const TextPair> fields_texts();
// The map editor's (text_editor.cpp).
[[nodiscard]] std::span<const TextPair> editor_texts();

} // namespace openrts::ui
