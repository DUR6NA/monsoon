#include "wire/parser.hpp"

#include <algorithm>
#include <cstring>
#include <format>

#include "base/byte_io.hpp"

namespace mn::wire {

const char* message_type_name(MessageType t) {
    switch (t) {
        case MessageType::handshake_info_hash: return "handshake (info hash)";
        case MessageType::handshake: return "handshake";
        case MessageType::keep_alive: return "keep-alive";
        case MessageType::choke: return "choke";
        case MessageType::unchoke: return "unchoke";
        case MessageType::interested: return "interested";
        case MessageType::not_interested: return "not_interested";
        case MessageType::have: return "have";
        case MessageType::bitfield: return "bitfield";
        case MessageType::request: return "request";
        case MessageType::piece: return "piece";
        case MessageType::cancel: return "cancel";
        case MessageType::port: return "port";
        case MessageType::suggest_piece: return "suggest_piece";
        case MessageType::have_all: return "have_all";
        case MessageType::have_none: return "have_none";
        case MessageType::reject_request: return "reject_request";
        case MessageType::allowed_fast: return "allowed_fast";
        case MessageType::extended: return "extended";
        case MessageType::hash_request: return "hash_request";
        case MessageType::hashes: return "hashes";
        case MessageType::hash_reject: return "hash_reject";
        case MessageType::unknown: return "unknown";
    }
    return "unknown";
}

namespace {
constexpr size_t kShrinkAbove = 256 * 1024;  // release an idle buffer larger than this
constexpr size_t kMinChunk = 16 * 1024 + 64;

const char* id_name(u8 id) {
    switch (id) {
        case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 9:
        case 13: case 14: case 15: case 16: case 17: case 20: case 21: case 22: case 23:
            return msg_id_name(static_cast<MsgId>(id));
        default: return "unknown";
    }
}
}  // namespace

Parser::Parser(bool expect_handshake, ParserLimits limits)
    : limits_(limits), stage_(expect_handshake ? Stage::handshake_head : Stage::messages) {}

void Parser::reset(bool expect_handshake) {
    stage_ = expect_handshake ? Stage::handshake_head : Stage::messages;
    rd_ = wr_ = 0;
    if (buf_.capacity() > kShrinkAbove) Bytes().swap(buf_);
    hs_ = {};
    error_ = {};
}

MutByteSpan Parser::prepare(size_t n) {
    if (n == 0) n = 1;
    if (rd_ == wr_) {
        rd_ = wr_ = 0;
        if (buf_.capacity() > kShrinkAbove && n < kShrinkAbove) Bytes().swap(buf_);
    }
    if (buf_.size() - wr_ < n) {
        if (rd_ > 0) {  // compact: move the unparsed tail to the front
            std::memmove(buf_.data(), buf_.data() + rd_, wr_ - rd_);
            wr_ -= rd_;
            rd_ = 0;
        }
        if (buf_.size() - wr_ < n) {
            size_t want = std::max({wr_ + n, buf_.size() + buf_.size() / 2, kMinChunk});
            buf_.resize(want);
        }
    }
    return {buf_.data() + wr_, buf_.size() - wr_};
}

void Parser::commit(size_t n) { wr_ += std::min(n, buf_.size() - wr_); }

void Parser::feed(ByteSpan data) {
    if (data.empty()) return;
    MutByteSpan dst = prepare(data.size());
    std::memcpy(dst.data(), data.data(), data.size());
    commit(data.size());
}

Error Parser::feed(ByteSpan data, std::vector<Message>& out) {
    feed(data);
    Message m;
    for (;;) {
        ParseStatus r = next(m);
        if (r == ParseStatus::message) {
            out.push_back(m);
            continue;
        }
        if (r == ParseStatus::error) return error_;
        return {};
    }
}

ParseStatus Parser::fail(std::string detail) {
    error_ = Error(Errc::protocol_error, std::move(detail));
    return ParseStatus::error;
}

u32 Parser::max_length_for(u8 id) const {
    auto clamp = [](u64 v) { return static_cast<u32>(std::min<u64>(v, 0xFFFFFFFFu)); };
    switch (id) {
        case 0: case 1: case 2: case 3: case 14: case 15: return 1;
        case 4: case 13: case 17: return 5;
        case 6: case 8: case 16: return 13;
        case 9: return 3;
        case 5: {
            u64 n = num_pieces_ ? num_pieces_ : limits_.max_pieces_unknown;
            return clamp(1 + (n + 7) / 8);
        }
        case 7: return clamp(9ull + limits_.max_block);
        case 20: return clamp(2ull + limits_.max_extended);
        case 21: case 23: return 49;
        case 22: return clamp(49ull + limits_.max_hashes);
        default: return clamp(1ull + limits_.max_unknown);
    }
}

ParseStatus Parser::next(Message& out) {
    if (error_) return ParseStatus::error;
    size_t avail = wr_ - rd_;
    const u8* p = buf_.data() + rd_;

    switch (stage_) {
        case Stage::handshake_head: {
            if (avail == 0) return ParseStatus::need_more;
            // Reject early: a wrong first byte or protocol string means this is not
            // a plaintext BitTorrent stream (e.g. an MSE peer sent to the wrong path).
            if (p[0] != protocol_name.size())
                return fail(std::format("bad handshake: protocol string length {}", p[0]));
            size_t have_pstr = std::min<size_t>(avail - 1, protocol_name.size());
            if (std::memcmp(p + 1, protocol_name.data(), have_pstr) != 0)
                return fail("bad handshake: not the BitTorrent protocol");
            if (avail < handshake_info_hash_end) return ParseStatus::need_more;
            std::memcpy(hs_.reserved.data(), p + 20, 8);
            std::memcpy(hs_.info_hash.bytes.data(), p + 28, 20);
            rd_ += handshake_info_hash_end;
            stage_ = Stage::handshake_peer_id;
            out = Message{};
            out.type = MessageType::handshake_info_hash;
            out.payload = ByteSpan(p, handshake_info_hash_end);
            return ParseStatus::message;
        }
        case Stage::handshake_peer_id: {
            if (avail < 20) return ParseStatus::need_more;
            std::memcpy(hs_.peer_id.bytes.data(), p, 20);
            rd_ += 20;
            stage_ = Stage::messages;
            out = Message{};
            out.type = MessageType::handshake;
            out.payload = ByteSpan(p, 20);
            return ParseStatus::message;
        }
        case Stage::messages: break;
    }

    if (avail < 4) return ParseStatus::need_more;
    u32 len = load_be32(p);
    if (len == 0) {
        rd_ += 4;
        out = Message{};
        out.type = MessageType::keep_alive;
        return ParseStatus::message;
    }
    if (avail < 5) return ParseStatus::need_more;
    u8 id = p[4];
    u32 max_len = max_length_for(id);
    if (len > max_len)
        return fail(std::format("{} message (id {}) too long: {} bytes, limit {}", id_name(id), id, len, max_len));
    if (avail - 4 < len) return ParseStatus::need_more;
    ByteSpan body(p + 5, len - 1);
    rd_ += 4 + static_cast<size_t>(len);
    return parse_body(id, body, out);
}

ParseStatus Parser::parse_body(u8 id, ByteSpan body, Message& out) {
    out = Message{};
    out.raw_id = id;
    auto exact = [&](size_t n, MessageType t) -> bool {
        out.type = t;
        return body.size() == n;
    };
    auto bad_len = [&]() {
        return fail(std::format("{} message has invalid length {}", id_name(id), body.size() + 1));
    };
    auto check_index = [&](u32 idx) -> bool { return num_pieces_ == 0 || idx < num_pieces_; };
    auto bad_index = [&](u32 idx) {
        return fail(std::format("{} message: piece index {} out of range ({} pieces)", id_name(id), idx, num_pieces_));
    };

    switch (id) {
        case 0: return exact(0, MessageType::choke) ? ParseStatus::message : bad_len();
        case 1: return exact(0, MessageType::unchoke) ? ParseStatus::message : bad_len();
        case 2: return exact(0, MessageType::interested) ? ParseStatus::message : bad_len();
        case 3: return exact(0, MessageType::not_interested) ? ParseStatus::message : bad_len();
        case 14: return exact(0, MessageType::have_all) ? ParseStatus::message : bad_len();
        case 15: return exact(0, MessageType::have_none) ? ParseStatus::message : bad_len();
        case 4: case 13: case 17: {
            MessageType t = id == 4 ? MessageType::have : id == 13 ? MessageType::suggest_piece : MessageType::allowed_fast;
            if (!exact(4, t)) return bad_len();
            out.index = load_be32(body.data());
            if (!check_index(out.index)) return bad_index(out.index);
            return ParseStatus::message;
        }
        case 5: {
            out.type = MessageType::bitfield;
            if (num_pieces_ != 0) {
                size_t want = (static_cast<size_t>(num_pieces_) + 7) / 8;
                if (body.size() != want)
                    return fail(std::format("bitfield has {} bytes, expected {} for {} pieces", body.size(), want,
                                            num_pieces_));
            } else if (body.empty()) {
                return bad_len();
            }
            out.payload = body;
            return ParseStatus::message;
        }
        case 6: case 8: case 16: {
            MessageType t = id == 6 ? MessageType::request : id == 8 ? MessageType::cancel : MessageType::reject_request;
            if (!exact(12, t)) return bad_len();
            out.index = load_be32(body.data());
            out.begin = load_be32(body.data() + 4);
            out.length = load_be32(body.data() + 8);
            if (!check_index(out.index)) return bad_index(out.index);
            return ParseStatus::message;
        }
        case 7: {
            out.type = MessageType::piece;
            if (body.size() < 8) return bad_len();
            out.index = load_be32(body.data());
            out.begin = load_be32(body.data() + 4);
            out.payload = body.subspan(8);
            out.length = static_cast<u32>(out.payload.size());
            if (!check_index(out.index)) return bad_index(out.index);
            return ParseStatus::message;
        }
        case 9: {
            if (!exact(2, MessageType::port)) return bad_len();
            out.port = load_be16(body.data());
            return ParseStatus::message;
        }
        case 20: {
            out.type = MessageType::extended;
            if (body.empty()) return bad_len();
            out.ext_id = body[0];
            out.payload = body.subspan(1);
            return ParseStatus::message;
        }
        case 21: case 22: case 23: {
            out.type = id == 21 ? MessageType::hash_request : id == 22 ? MessageType::hashes : MessageType::hash_reject;
            if (id == 22 ? (body.size() < 48 || (body.size() - 48) % 32 != 0) : body.size() != 48) return bad_len();
            std::memcpy(out.hash.pieces_root.bytes.data(), body.data(), 32);
            out.hash.base_layer = load_be32(body.data() + 32);
            out.hash.index = load_be32(body.data() + 36);
            out.hash.length = load_be32(body.data() + 40);
            out.hash.proof_layers = load_be32(body.data() + 44);
            out.payload = body.subspan(48);
            return ParseStatus::message;
        }
        default:
            out.type = MessageType::unknown;
            out.payload = body;
            return ParseStatus::message;
    }
}

}  // namespace mn::wire
