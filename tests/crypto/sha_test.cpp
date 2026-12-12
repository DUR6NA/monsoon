#include "base/test.hpp"
#include "crypto/sha1.hpp"
#include "crypto/sha256.hpp"

using namespace mn;
using namespace mn::crypto;

TEST(sha1_vectors) {
    CHECK_EQ(sha1("").hex(), std::string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK_EQ(sha1("abc").hex(), std::string("a9993e364706816aba3e25717850c26c9cd0d89d"));
    CHECK_EQ(sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").hex(),
             std::string("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
    std::string million(1000000, 'a');
    CHECK_EQ(sha1(million).hex(), std::string("34aa973cd4c4daa4f61eeb2bdbad27316534016f"));
}

TEST(sha1_incremental_matches_oneshot) {
    std::string data;
    for (int i = 0; i < 1000; ++i) data += static_cast<char>(i * 7);
    for (size_t split = 0; split < data.size(); split += 37) {
        Sha1 h;
        h.update(std::string_view(data).substr(0, split));
        h.update(std::string_view(data).substr(split));
        CHECK(h.finish() == sha1(data));
    }
}

TEST(sha256_vectors) {
    CHECK_EQ(sha256("").hex(), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(sha256("abc").hex(), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").hex(),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    std::string million(1000000, 'a');
    CHECK_EQ(sha256(million).hex(), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}
