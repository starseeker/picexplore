# Minimum required version of CMake
cmake_minimum_required(VERSION 3.12)

project(picexplore)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Compiler flags (GCC/Clang vs MSVC)
if(MSVC)
    set(PICEXPLORE_STRICT_FLAGS /W3 /wd4996 /wd4244 /wd4267 /wd4018 /wd4100 /bigobj)
    set(PICEXPLORE_THIRD_PARTY_FLAGS /W0)
    set(PICEXPLORE_TEST_FLAGS /UNDEBUG)
else()
    set(PICEXPLORE_STRICT_FLAGS -g -O2 -Wall -Wextra -Wno-unused-parameter)
    set(PICEXPLORE_THIRD_PARTY_FLAGS -g -O2)
    set(PICEXPLORE_TEST_FLAGS -g -O2 -UNDEBUG)
endif()

# Find required system packages
find_package(FLTK REQUIRED)

add_library(picexplore_fltk INTERFACE)
if(TARGET fltk::fltk)
    target_link_libraries(picexplore_fltk INTERFACE fltk::fltk)
else()
    target_include_directories(picexplore_fltk SYSTEM INTERFACE ${FLTK_INCLUDE_DIR})
    target_link_libraries(picexplore_fltk INTERFACE ${FLTK_LIBRARIES})
endif()

# FindFLTK's module fallback finds the FLTK header directory but drops
# additional compiler flags, such as the include path for Cairo-enabled FLTK.
if(UNIX AND NOT CMAKE_CROSSCOMPILING AND FLTK_CONFIG_SCRIPT AND NOT TARGET fltk::fltk)
    execute_process(
        COMMAND "${FLTK_CONFIG_SCRIPT}" --cxxflags
        RESULT_VARIABLE fltk_cxxflags_result
        OUTPUT_VARIABLE fltk_cxxflags
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(fltk_cxxflags_result STREQUAL "0" AND fltk_cxxflags)
        target_compile_options(picexplore_fltk INTERFACE "SHELL:${fltk_cxxflags}")
    endif()
endif()

if(WIN32)
    find_package(JPEG REQUIRED)
    find_package(PNG REQUIRED)
    find_package(ZLIB REQUIRED)
    find_package(TIFF REQUIRED)
    set(JPEG_LIBRARIES JPEG::JPEG)
    set(JPEG_INCLUDE_DIRS ${JPEG_INCLUDE_DIR})
    set(PNG_LIBRARIES PNG::PNG)
    set(PNG_INCLUDE_DIRS ${PNG_INCLUDE_DIR})
    set(ZLIB_LIBRARIES ZLIB::ZLIB)
    set(ZLIB_INCLUDE_DIRS ${ZLIB_INCLUDE_DIR})
    set(TIFF_LIBRARIES TIFF::TIFF)
    set(TIFF_INCLUDE_DIRS ${TIFF_INCLUDE_DIR})

    find_package(WebP CONFIG QUIET)
    if(WebP_FOUND AND TARGET WebP::webp)
        set(WEBP_LIBRARIES WebP::webp)
        set(WEBP_INCLUDE_DIRS "")
        if(TARGET WebP::webpdemux)
            set(WEBPDEMUX_FOUND TRUE)
            set(WEBPDEMUX_LIBRARIES WebP::webpdemux)
            set(WEBPDEMUX_INCLUDE_DIRS "")
        endif()
    else()
        find_path(WEBP_INCLUDE_DIR webp/decode.h)
        find_library(WEBP_LIBRARY NAMES webp libwebp)
        if(NOT WEBP_INCLUDE_DIR OR NOT WEBP_LIBRARY)
            message(FATAL_ERROR "libwebp not found. Please install libwebp (e.g., via vcpkg install libwebp).")
        endif()
        set(WEBP_LIBRARIES ${WEBP_LIBRARY})
        set(WEBP_INCLUDE_DIRS ${WEBP_INCLUDE_DIR})
        find_library(WEBPDEMUX_LIBRARY NAMES webpdemux libwebpdemux)
        if(WEBPDEMUX_LIBRARY)
            set(WEBPDEMUX_FOUND TRUE)
            set(WEBPDEMUX_LIBRARIES ${WEBPDEMUX_LIBRARY})
            set(WEBPDEMUX_INCLUDE_DIRS ${WEBP_INCLUDE_DIR})
        endif()
    endif()

    find_package(OpenJPEG CONFIG QUIET)
    if(OpenJPEG_FOUND AND TARGET openjp2)
        set(OPENJP2_FOUND TRUE)
        set(OPENJP2_LIBRARIES openjp2)
        set(OPENJP2_INCLUDE_DIRS "")
    endif()
    find_package(LibArchive QUIET)
    if(LibArchive_FOUND)
        set(LIBARCHIVE_FOUND TRUE)
        set(LIBARCHIVE_LIBRARIES ${LibArchive_LIBRARIES})
        set(LIBARCHIVE_INCLUDE_DIRS ${LibArchive_INCLUDE_DIRS})
    endif()
    find_package(lcms2 CONFIG QUIET)
    if(lcms2_FOUND AND TARGET lcms2::lcms2)
        set(LCMS2_FOUND TRUE)
        set(LCMS2_LIBRARIES lcms2::lcms2)
        set(LCMS2_INCLUDE_DIRS "")
    endif()
else()
    find_package(PkgConfig)
    if(PkgConfig_FOUND)
        pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
        pkg_check_modules(PNG REQUIRED IMPORTED_TARGET libpng)
        pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
        pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp)
        pkg_check_modules(WEBPDEMUX IMPORTED_TARGET libwebpdemux)
        pkg_check_modules(TIFF REQUIRED IMPORTED_TARGET libtiff-4)
        pkg_check_modules(OPENJP2 IMPORTED_TARGET libopenjp2)
        pkg_check_modules(LIBARCHIVE IMPORTED_TARGET libarchive)
        pkg_check_modules(AVIF IMPORTED_TARGET libavif)
        pkg_check_modules(JXL IMPORTED_TARGET libjxl)
        pkg_check_modules(LCMS2 IMPORTED_TARGET lcms2)
        set(JPEG_LIBRARIES PkgConfig::JPEG)
        set(PNG_LIBRARIES PkgConfig::PNG)
        set(ZLIB_LIBRARIES PkgConfig::ZLIB)
        set(WEBP_LIBRARIES PkgConfig::WEBP)
        set(TIFF_LIBRARIES PkgConfig::TIFF)
        if(WEBPDEMUX_FOUND)
            set(WEBPDEMUX_LIBRARIES PkgConfig::WEBPDEMUX)
        endif()
        if(OPENJP2_FOUND)
            set(OPENJP2_LIBRARIES PkgConfig::OPENJP2)
        endif()
        if(LIBARCHIVE_FOUND)
            set(LIBARCHIVE_LIBRARIES PkgConfig::LIBARCHIVE)
        endif()
        if(AVIF_FOUND)
            set(AVIF_LIBRARIES PkgConfig::AVIF)
        endif()
        if(JXL_FOUND)
            set(JXL_LIBRARIES PkgConfig::JXL)
        endif()
        if(LCMS2_FOUND)
            set(LCMS2_LIBRARIES PkgConfig::LCMS2)
        endif()
        option(PICEXPLORE_ENABLE_LIBHEIF "Enable optional shared-library-only HEIF/HEIC support via LGPL libheif" ON)
        if(PICEXPLORE_ENABLE_LIBHEIF)
            pkg_check_modules(HEIF libheif)
            if(HEIF_FOUND)
                find_library(HEIF_SHARED_LIBRARY NAMES heif PATHS ${HEIF_LIBRARY_DIRS})
                if(HEIF_SHARED_LIBRARY AND NOT HEIF_SHARED_LIBRARY MATCHES "\\.a$")
                    set(PICEXPLORE_USE_LIBHEIF TRUE)
                    message(STATUS "Found shared libheif (optional LGPL): ${HEIF_SHARED_LIBRARY}")
                else()
                    message(STATUS "Skipping libheif: shared library not found (static linking disallowed for LGPL)")
                endif()
            endif()
        endif()
    else()
        find_package(JPEG REQUIRED)
        find_package(PNG REQUIRED)
        find_package(ZLIB REQUIRED)
        find_package(WebP REQUIRED)
        find_package(TIFF REQUIRED)
        set(JPEG_LIBRARIES ${JPEG_LIBRARIES})
        set(JPEG_INCLUDE_DIRS ${JPEG_INCLUDE_DIR})
        set(PNG_LIBRARIES ${PNG_LIBRARIES})
        set(PNG_INCLUDE_DIRS ${PNG_INCLUDE_DIR})
        set(ZLIB_LIBRARIES ${ZLIB_LIBRARIES})
        set(ZLIB_INCLUDE_DIRS ${ZLIB_INCLUDE_DIRS})
        set(WEBP_LIBRARIES ${WEBP_LIBRARIES})
        set(WEBP_INCLUDE_DIRS ${WEBP_INCLUDE_DIRS})
        set(TIFF_LIBRARIES ${TIFF_LIBRARIES})
        set(TIFF_INCLUDE_DIRS ${TIFF_INCLUDE_DIR})
    endif()
endif()

# Third-party dependencies paths
set(XXHASH_DIR ${CMAKE_SOURCE_DIR}/third_party/xxHash)
set(STB_DIR ${CMAKE_SOURCE_DIR}/third_party/stb)
set(LMDB_DIR ${CMAKE_SOURCE_DIR}/third_party/lmdb/libraries/liblmdb)
set(CXXOPTS_DIR ${CMAKE_SOURCE_DIR}/third_party/cxxopts)
set(CONCURRENTQUEUE_DIR ${CMAKE_SOURCE_DIR}/third_party/concurrentqueue)
set(VLSIFT_DIR ${CMAKE_SOURCE_DIR}/third_party/vlsift)
set(JBIG2_DIR ${CMAKE_SOURCE_DIR}/third_party/jbig2)
set(DJVU_DIR ${CMAKE_SOURCE_DIR}/third_party/djvu)

# xxHash - compile the source
add_library(xxhash STATIC ${XXHASH_DIR}/xxhash.c)
target_include_directories(xxhash PUBLIC ${XXHASH_DIR})

# LMDB - compile the source
add_library(lmdb STATIC ${LMDB_DIR}/mdb.c ${LMDB_DIR}/midl.c)
target_include_directories(lmdb PUBLIC ${LMDB_DIR})
target_compile_definitions(lmdb PRIVATE MDB_MAXKEYSIZE=511)
target_compile_options(lmdb PRIVATE ${PICEXPLORE_THIRD_PARTY_FLAGS})

# Third-party compiled libraries (built without strict project warnings)
add_library(picexplore_third_party STATIC
    third_party/TinyEXIF.cpp
    third_party/nanosvg/nanosvg_impl.cpp
    third_party/vlsift/vl_sift.cpp
    third_party/jbig2/jbig2/JBig2_ArithIntDecoder.cpp
    third_party/jbig2/jbig2/JBig2_Context.cpp
    third_party/jbig2/jbig2/JBig2_GeneralDecoder.cpp
    third_party/jbig2/jbig2/JBig2_HuffmanDecoder.cpp
    third_party/jbig2/jbig2/JBig2_HuffmanTable.cpp
    third_party/jbig2/jbig2/JBig2_Image.cpp
    third_party/jbig2/jbig2/JBig2_Object.cpp
    third_party/jbig2/jbig2/JBig2_PatternDict.cpp
    third_party/jbig2/jbig2/JBig2_Segment.cpp
    third_party/jbig2/jbig2/JBig2_SymbolDict.cpp
    third_party/jbig2/support/fx_codec_fax.cpp
    third_party/jbig2/support/module.cpp
)
target_include_directories(picexplore_third_party PUBLIC
    ${CMAKE_SOURCE_DIR}/third_party
    ${VLSIFT_DIR}
    ${JBIG2_DIR}
)
target_compile_definitions(picexplore_third_party PUBLIC
    TINYEXIF_NO_XMP_SUPPORT
    PICEXPLORE_HAVE_JBIG2=1
    $<$<BOOL:${WIN32}>:_USE_MATH_DEFINES;NOMINMAX;WIN32_LEAN_AND_MEAN;_CRT_SECURE_NO_WARNINGS>
)
target_compile_options(picexplore_third_party PRIVATE ${PICEXPLORE_THIRD_PARTY_FLAGS})

# Platform-specific core sources (macOS/Linux share POSIX; Windows uses Win32)
set(PICEXPLORE_PLATFORM_CORE_SOURCES "")
if(UNIX)
    list(APPEND PICEXPLORE_PLATFORM_CORE_SOURCES src/platform_posix.cpp)
elseif(WIN32)
    list(APPEND PICEXPLORE_PLATFORM_CORE_SOURCES src/platform_win32.cpp)
endif()

option(PICEXPLORE_ENABLE_LIBREOFFICE "Build optional isolated LibreOfficeKit helper for legacy Office documents" ON)
if(PICEXPLORE_ENABLE_LIBREOFFICE AND NOT WIN32)
    find_path(LIBREOFFICEKIT_INCLUDE_DIR LibreOfficeKit/LibreOfficeKit.hxx
        PATHS /usr/include /usr/local/include /opt/homebrew/include)
    if(LIBREOFFICEKIT_INCLUDE_DIR)
        message(STATUS "Found LibreOfficeKit headers: ${LIBREOFFICEKIT_INCLUDE_DIR}")
    endif()
endif()

# Pure C++17 MIT-licensed DjVu decoder (translated from matyushkin/djvu-rs)
add_library(djvu_decode STATIC
    third_party/djvu/djvu_zp.cpp
    third_party/djvu/djvu_bzz.cpp
    third_party/djvu/djvu_iff.cpp
    third_party/djvu/djvu_iw44.cpp
    third_party/djvu/djvu_jb2.cpp
    third_party/djvu/djvu_document.cpp
)
target_include_directories(djvu_decode PUBLIC ${DJVU_DIR})
target_compile_options(djvu_decode PRIVATE ${PICEXPLORE_STRICT_FLAGS})

# Core non-GUI library (shared by CLI, GUI, and unit tests)
add_library(picexplore_core STATIC
    src/archive_image_reader.cpp
    src/color_management.cpp
    src/database.cpp
    src/djvu_image_reader.cpp
    src/file_discovery.cpp
    src/image_codecs.cpp
    src/lok_bridge.cpp
    src/pdf_filters.cpp
    src/pdf_image_reader.cpp
    src/pdf_security.cpp
    src/raw_preview.cpp
    src/sift_feature.cpp
    src/utils.cpp
    src/virtual_paths.cpp
    src/gui/app_settings.cpp
    ${PICEXPLORE_PLATFORM_CORE_SOURCES}
)
target_include_directories(picexplore_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/src/cli
    ${CMAKE_SOURCE_DIR}/src/gui
    ${CMAKE_SOURCE_DIR}
)
target_include_directories(picexplore_core SYSTEM PUBLIC
    ${XXHASH_DIR}
    ${STB_DIR}
    ${LMDB_DIR}
    ${CXXOPTS_DIR}/include
    ${CONCURRENTQUEUE_DIR}
    ${VLSIFT_DIR}
    ${JBIG2_DIR}
    ${CMAKE_SOURCE_DIR}/third_party
    ${JPEG_INCLUDE_DIRS}
    ${PNG_INCLUDE_DIRS}
    ${ZLIB_INCLUDE_DIRS}
    ${WEBP_INCLUDE_DIRS}
    ${TIFF_INCLUDE_DIRS}
)
target_link_libraries(picexplore_core PUBLIC
    picexplore_third_party
    djvu_decode
    xxhash
    lmdb
    ${JPEG_LIBRARIES}
    ${PNG_LIBRARIES}
    ${ZLIB_LIBRARIES}
    ${WEBP_LIBRARIES}
    ${TIFF_LIBRARIES}
)
target_compile_definitions(picexplore_core PUBLIC
    $<$<BOOL:${UNIX}>:_LARGEFILE64_SOURCE;_FILE_OFFSET_BITS=64>
    $<$<BOOL:${WIN32}>:_USE_MATH_DEFINES;NOMINMAX;WIN32_LEAN_AND_MEAN;_CRT_SECURE_NO_WARNINGS>
    TINYEXIF_NO_XMP_SUPPORT
)
if(WIN32)
    target_link_libraries(picexplore_core PUBLIC shell32 advapi32)
endif()
if(WEBPDEMUX_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${WEBPDEMUX_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${WEBPDEMUX_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_WEBPDEMUX=1)
endif()
if(OPENJP2_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${OPENJP2_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${OPENJP2_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_OPENJPEG=1)
endif()
if(AVIF_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${AVIF_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${AVIF_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_AVIF=1)
endif()
if(JXL_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${JXL_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${JXL_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_JXL=1)
endif()
if(LCMS2_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${LCMS2_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${LCMS2_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_LCMS2=1)
endif()
if(PICEXPLORE_USE_LIBHEIF)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${HEIF_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${HEIF_SHARED_LIBRARY})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_HEIF=1)
endif()
if(LIBARCHIVE_FOUND)
    target_include_directories(picexplore_core SYSTEM PUBLIC ${LIBARCHIVE_INCLUDE_DIRS})
    target_link_libraries(picexplore_core PUBLIC ${LIBARCHIVE_LIBRARIES})
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_LIBARCHIVE=1)
endif()
if(LIBREOFFICEKIT_INCLUDE_DIR)
    target_compile_definitions(picexplore_core PUBLIC PICEXPLORE_HAVE_LIBREOFFICEKIT=1)
endif()
target_compile_options(picexplore_core PRIVATE ${PICEXPLORE_STRICT_FLAGS})

# Platform-specific file watcher backend (Linux: inotify, macOS: FSEvents, Windows: ReadDirectoryChangesW)
set(PICEXPLORE_WATCHER_SOURCES src/gui/file_watcher_factory.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND PICEXPLORE_WATCHER_SOURCES src/gui/inotify_watcher.cpp)
elseif(APPLE)
    list(APPEND PICEXPLORE_WATCHER_SOURCES src/gui/fsevents_watcher.cpp)
elseif(WIN32)
    list(APPEND PICEXPLORE_WATCHER_SOURCES src/gui/win32_watcher.cpp)
endif()

# Shared application services (catalog, layout, pipelines, PDF, watcher)
add_library(picexplore_services STATIC
    src/cli/cli_scan.cpp
    src/cli/pdf.cpp
    src/gui/catalog_session.cpp
    src/gui/image_store.cpp
    src/gui/layout_engine.cpp
    src/gui/file_type_colors.cpp
    src/gui/scan_coordinator.cpp
    src/gui/thumbnail_pipeline.cpp
    src/gui/full_res_loader.cpp
    src/gui/tile_manager.cpp
    ${PICEXPLORE_WATCHER_SOURCES}
)
target_link_libraries(picexplore_services PUBLIC
    picexplore_core
    picexplore_fltk
)
if(APPLE)
    target_link_libraries(picexplore_services PUBLIC "-framework CoreServices")
endif()
target_compile_options(picexplore_services PRIVATE ${PICEXPLORE_STRICT_FLAGS})

# GUI presentation components (shared by main executable and GUI tests)
add_library(picexplore_ui STATIC
    src/gui/main_window.cpp
    src/gui/main_window_actions.cpp
    src/gui/main_window_menus.cpp
    src/gui/thumbnail_scheduler.cpp
    src/gui/virtual_viewport.cpp
    src/gui/info_panel.cpp
    src/gui/pdf_export_dialog.cpp
)
target_link_libraries(picexplore_ui PUBLIC
    picexplore_services
    picexplore_fltk
)
target_compile_options(picexplore_ui PRIVATE ${PICEXPLORE_STRICT_FLAGS})

# Test programs
enable_testing()
add_subdirectory(tests)

# Single unified picexplore executable
add_executable(picexplore
    src/main.cpp
)
target_link_libraries(picexplore PRIVATE
    picexplore_ui
)
target_compile_options(picexplore PRIVATE ${PICEXPLORE_STRICT_FLAGS})

# Optional isolated persistent LibreOfficeKit helper (no hard link to LibreOffice .so; uses runtime dlopen)
if(LIBREOFFICEKIT_INCLUDE_DIR)
    add_executable(picexplore-lok-helper
        src/lok_helper.cpp
    )
    target_include_directories(picexplore-lok-helper SYSTEM PRIVATE ${LIBREOFFICEKIT_INCLUDE_DIR})
    target_link_libraries(picexplore-lok-helper PRIVATE ${CMAKE_DL_LIBS})
    target_compile_options(picexplore-lok-helper PRIVATE ${PICEXPLORE_STRICT_FLAGS})
endif()
