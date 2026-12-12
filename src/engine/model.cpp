#include "engine/model.hpp"

namespace mn::engine {

std::string describe_peer_state(const PeerRow& p) {
    if (p.web_seed) return p.down_rate > 0 ? "Web seed: downloading" : "Web seed";
    if (p.down_rate > 512 && p.up_rate > 512) return "Trading data";
    if (p.down_rate > 512) return "Sending to you";
    if (p.up_rate > 512) return "Downloading from you";
    if (p.snubbed) return "Stopped sending (snubbed)";
    if (p.we_interested && p.they_choke_us) return "Busy: not sending to you";
    if (p.we_interested && !p.they_choke_us) return "Ready to send";
    if (!p.we_interested && !p.seed) return p.they_interested ? "Wants your data" : "Nothing you need";
    if (p.seed && !p.we_interested) return "Seed (you have everything)";
    return "Idle";
}

}  // namespace mn::engine
