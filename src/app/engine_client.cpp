// Creates the real engine client. (The engine session is being integrated;
// until then only demo mode is available.)
#include <memory>
#include <string>

#include "engine/client.hpp"

namespace mn::app {

std::unique_ptr<engine::Client> make_engine_client(const std::string& state_dir, std::string& error) {
    (void)state_dir;
    error = "this build has no engine yet; run with --demo";
    return nullptr;
}

}  // namespace mn::app
