#include "crypto/sha_dispatch.hpp"

namespace mn::crypto::detail {

// Hardware implementations (SHA-NI, ARMv8 crypto extensions) are selected here
// once they exist; until then the portable code is used everywhere.
const ShaImpl& sha_impl() {
    static const ShaImpl impl = [] {
        ShaImpl i{};
        i.sha1 = sha1_blocks_portable;
        i.sha1_name = "portable";
        i.sha256 = sha256_blocks_portable;
        i.sha256_name = "portable";
        return i;
    }();
    return impl;
}

}  // namespace mn::crypto::detail
