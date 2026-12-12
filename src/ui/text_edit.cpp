#include "ui/text_edit.hpp"

#include <algorithm>

namespace mn::ui {

namespace {
bool is_cont(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }
bool is_word_char(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    return u >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
}  // namespace

void TextEdit::set_text(std::string t) {
    text = std::move(t);
    caret = anchor = text.size();
    undo_.clear();
    redo_.clear();
}

std::string TextEdit::selected_text() const { return text.substr(sel_begin(), sel_end() - sel_begin()); }

size_t TextEdit::prev_cp(size_t i) const {
    if (i == 0) return 0;
    --i;
    while (i > 0 && is_cont(text[i])) --i;
    return i;
}
size_t TextEdit::next_cp(size_t i) const {
    if (i >= text.size()) return text.size();
    ++i;
    while (i < text.size() && is_cont(text[i])) ++i;
    return i;
}
size_t TextEdit::prev_word(size_t i) const {
    while (i > 0 && !is_word_char(text[prev_cp(i)])) i = prev_cp(i);
    while (i > 0 && is_word_char(text[prev_cp(i)])) i = prev_cp(i);
    return i;
}
size_t TextEdit::next_word(size_t i) const {
    while (i < text.size() && !is_word_char(text[i])) i = next_cp(i);
    while (i < text.size() && is_word_char(text[i])) i = next_cp(i);
    return i;
}

void TextEdit::snapshot() {
    undo_.push_back({text, caret, anchor});
    if (undo_.size() > 200) undo_.erase(undo_.begin());
    redo_.clear();
}

void TextEdit::erase_range(size_t a, size_t b) {
    if (a >= b) return;
    text.erase(a, b - a);
    caret = anchor = a;
}

void TextEdit::insert(std::string_view s) {
    std::string clean;
    clean.reserve(s.size());
    for (char c : s) {
        if (c == '\r' || c == '\n') {
            if (!clean.empty() && clean.back() != ' ') clean += ' ';
            continue;
        }
        if (static_cast<unsigned char>(c) < 0x20 && c != '\t') continue;
        clean += c == '\t' ? ' ' : c;
    }
    if (clean.empty() && !has_selection()) return;
    snapshot();
    erase_range(sel_begin(), sel_end());
    if (max_bytes && text.size() + clean.size() > max_bytes) {
        size_t room = max_bytes > text.size() ? max_bytes - text.size() : 0;
        while (room > 0 && room < clean.size() && is_cont(clean[room])) --room;
        clean.resize(std::min(room, clean.size()));
    }
    text.insert(caret, clean);
    caret += clean.size();
    anchor = caret;
}

void TextEdit::backspace(bool word) {
    if (has_selection()) {
        snapshot();
        erase_range(sel_begin(), sel_end());
        return;
    }
    if (caret == 0) return;
    snapshot();
    size_t from = word ? prev_word(caret) : prev_cp(caret);
    erase_range(from, caret);
}

void TextEdit::del(bool word) {
    if (has_selection()) {
        snapshot();
        erase_range(sel_begin(), sel_end());
        return;
    }
    if (caret >= text.size()) return;
    snapshot();
    size_t to = word ? next_word(caret) : next_cp(caret);
    erase_range(caret, to);
}

void TextEdit::move_left(bool word, bool select) {
    if (has_selection() && !select) {
        caret = anchor = sel_begin();
        return;
    }
    caret = word ? prev_word(caret) : prev_cp(caret);
    if (!select) anchor = caret;
}

void TextEdit::move_right(bool word, bool select) {
    if (has_selection() && !select) {
        caret = anchor = sel_end();
        return;
    }
    caret = word ? next_word(caret) : next_cp(caret);
    if (!select) anchor = caret;
}

void TextEdit::home(bool select) {
    caret = 0;
    if (!select) anchor = caret;
}
void TextEdit::end(bool select) {
    caret = text.size();
    if (!select) anchor = caret;
}
void TextEdit::select_all() {
    anchor = 0;
    caret = text.size();
}

void TextEdit::set_caret(size_t off, bool select) {
    off = std::min(off, text.size());
    while (off > 0 && off < text.size() && is_cont(text[off])) --off;
    caret = off;
    if (!select) anchor = caret;
}

void TextEdit::select_word_at(size_t off) {
    set_caret(off, false);
    size_t a = caret, b = caret;
    if (a < text.size() && is_word_char(text[a])) {
        while (a > 0 && is_word_char(text[prev_cp(a)])) a = prev_cp(a);
        while (b < text.size() && is_word_char(text[b])) b = next_cp(b);
    }
    anchor = a;
    caret = b;
}

bool TextEdit::undo() {
    if (undo_.empty()) return false;
    redo_.push_back({text, caret, anchor});
    State s = std::move(undo_.back());
    undo_.pop_back();
    text = std::move(s.text);
    caret = s.caret;
    anchor = s.anchor;
    return true;
}

bool TextEdit::redo() {
    if (redo_.empty()) return false;
    undo_.push_back({text, caret, anchor});
    State s = std::move(redo_.back());
    redo_.pop_back();
    text = std::move(s.text);
    caret = s.caret;
    anchor = s.anchor;
    return true;
}

}  // namespace mn::ui
