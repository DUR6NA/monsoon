monsoon_library(dht DEPS mn::base mn::crypto)
monsoon_tests(dht)

# Manual smoke test against the live Mainline DHT. Built with the tests so it
# keeps compiling, but deliberately not registered with CTest (needs Internet).
if(MONSOON_BUILD_TESTS)
  add_executable(monsoon_dht_live "${PROJECT_SOURCE_DIR}/tests/dht/live/dht_live.cpp")
  target_link_libraries(monsoon_dht_live PRIVATE mn::dht)
endif()
