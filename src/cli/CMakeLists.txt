add_executable(monsoon-cli main.cpp)
target_link_libraries(monsoon-cli PRIVATE mn::engine)
set_target_properties(monsoon-cli PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
