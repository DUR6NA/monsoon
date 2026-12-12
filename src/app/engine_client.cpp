// Creates the real engine client for the app.
#include <memory>
#include <string>

#include "app/platform.hpp"
#include "engine/session.hpp"

namespace mn::app {

std::unique_ptr<engine::Client> make_engine_client(const std::string& state_dir, std::string& error) {
    return engine::make_session_client(state_dir, default_download_dir(), error);
}

}  // namespace mn::app
