# Windows installer (Monsoon-Setup-<version>-<arch>.exe): one click, per user.
# Embeds monsoon.exe and the display serif; see setup.cpp.
set(_arch x64)
if(CMAKE_GENERATOR_PLATFORM MATCHES "[Aa][Rr][Mm]64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
  set(_arch arm64)
endif()

set(_ico "${PROJECT_SOURCE_DIR}/assets/monsoon.ico")
set(_serif "${PROJECT_SOURCE_DIR}/assets/fonts/InstrumentSerif-Regular.ttf")
set(_rc "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/setup.rc")
file(GENERATE OUTPUT "${_rc}" CONTENT "#include <windows.h>
LANGUAGE LANG_NEUTRAL, SUBLANG_NEUTRAL
1 ICON \"${_ico}\"
100 RCDATA \"$<TARGET_FILE:monsoon>\"
101 RCDATA \"${_serif}\"
VS_VERSION_INFO VERSIONINFO
FILEVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0
PRODUCTVERSION ${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_APP
BEGIN
  BLOCK \"StringFileInfo\"
  BEGIN
    BLOCK \"040904B0\"
    BEGIN
      VALUE \"CompanyName\", \"Monsoon\"
      VALUE \"FileDescription\", \"Monsoon Setup\"
      VALUE \"FileVersion\", \"${PROJECT_VERSION}\"
      VALUE \"ProductName\", \"Monsoon\"
      VALUE \"ProductVersion\", \"${PROJECT_VERSION}\"
      VALUE \"OriginalFilename\", \"Monsoon-Setup.exe\"
    END
  END
  BLOCK \"VarFileInfo\"
  BEGIN
    VALUE \"Translation\", 0x409, 1200
  END
END
")

add_executable(monsoon-setup WIN32 setup.cpp setup.manifest "${_rc}")
add_dependencies(monsoon-setup monsoon)
target_compile_definitions(monsoon-setup PRIVATE MONSOON_VERSION="${PROJECT_VERSION}" UNICODE _UNICODE)
set_target_properties(monsoon-setup PROPERTIES
  OUTPUT_NAME "Monsoon-Setup-${PROJECT_VERSION}-${_arch}"
  RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")
