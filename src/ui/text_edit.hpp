// Editing logic for single-line text fields (independent of rendering): caret
// and selection over UTF-8, word movement, clipboard-ready selection, undo.
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace mn::ui {

class TextEdit {
public:
    std::string text;
    size_t caret = 0;   // byte offset, always on a code point boundary
    size_t anchor = 0;  // selection anchor; == caret when nothing is selected

    void set_text(std::string t);
    bool has_selection() const { return caret != anchor; }
    size_t sel_begin() const { return caret < anchor ? caret : anchor; }
    size_t sel_end() const { return caret < anchor ? anchor : caret; }
    std::string selected_text() const;

    void insert(std::string_view s);    // replaces the selection; strips newlines
    void backspace(bool word);
    void del(bool word);
    void move_left(bool word, bool select);
    void move_right(bool word, bool select);
    void home(bool select);
    void end(bool select);
    void select_all();
    void set_caret(size_t byte_offset, bool select);
    void select_word_at(size_t byte_offset);
    bool undo();
    bool redo();

    // Optional maximum length in bytes (0 = unlimited).
    size_t max_bytes = 0;
    // Passwords: drawn as dots, no copy/cut, word movement treats it as one word.
    bool secret = false;

private:
    size_t prev_cp(size_t i) const;
    size_t next_cp(size_t i) const;
    size_t prev_word(size_t i) const;
    size_t next_word(size_t i) const;
    void erase_range(size_t a, size_t b);
    void snapshot();
    struct State {
        std::string text;
        size_t caret, anchor;
    };
    std::vector<State> undo_, redo_;
};

}  // namespace mn::ui
