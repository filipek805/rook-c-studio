cmake_minimum_required(VERSION 3.16)
project(RookCStudio VERSION 0.5.0 LANGUAGES C)

include(GNUInstallDirs)
include(CTest)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK REQUIRED IMPORTED_TARGET gtk+-3.0 gtksourceview-4)
pkg_check_modules(VTE QUIET IMPORTED_TARGET vte-2.91)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_executable(rook-c-studio
    src/main.c
    src/editor.c
    src/file_utils.c
)

target_include_directories(rook-c-studio PRIVATE src)
target_link_libraries(rook-c-studio PRIVATE PkgConfig::GTK)
if(VTE_FOUND)
    target_link_libraries(rook-c-studio PRIVATE PkgConfig::VTE)
    target_compile_definitions(rook-c-studio PRIVATE ROOK_HAVE_VTE=1)
    message(STATUS "VTE found: integrated interactive terminal enabled")
else()
    message(STATUS "VTE not found: terminal tab will show installation instructions")
endif()

target_compile_definitions(rook-c-studio PRIVATE
    ROOK_SOURCE_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
)
target_compile_options(rook-c-studio PRIVATE
    -Wall -Wextra -Wpedantic
    $<$<CONFIG:Debug>:-Wconversion>
)
set_target_properties(rook-c-studio PROPERTIES
    OUTPUT_NAME rook-c-studio
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

configure_file(data/rook-c-studio.desktop.in
               "${CMAKE_CURRENT_BINARY_DIR}/rook-c-studio.desktop" @ONLY)

install(TARGETS rook-c-studio
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(FILES data/rook.css
    DESTINATION "${CMAKE_INSTALL_DATADIR}/rook-c-studio"
)
install(FILES data/dev.rook.CStudio.svg
    DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/rook-c-studio.desktop"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
)

if(BUILD_TESTING)
    add_executable(file_utils_test tests/file_utils_test.c src/file_utils.c)
    target_include_directories(file_utils_test PRIVATE src)
    target_compile_options(file_utils_test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME file_utils COMMAND file_utils_test)
endif()
