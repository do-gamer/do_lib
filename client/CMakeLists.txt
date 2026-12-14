project(DarkTanos LANGUAGES CXX)

# Only the JNI headers are needed (no libjvm/AWT linking); headless JDKs are fine.
find_package(JNI QUIET)
if(NOT JAVA_INCLUDE_PATH OR NOT JAVA_INCLUDE_PATH2)
    message(FATAL_ERROR "JDK headers (jni.h) not found, install a JDK or set JAVA_HOME")
endif()

include_directories(${JAVA_INCLUDE_PATH} ${JAVA_INCLUDE_PATH2})

add_definitions(-DAPI_VERSION=${API_VERSION})

set(BROWSER_APPIMAGE_PATH "${CMAKE_SOURCE_DIR}/browser/dist/darkbot_browser_linux.AppImage")
if(NOT EXISTS "${BROWSER_APPIMAGE_PATH}")
    message(FATAL_ERROR "Required browser AppImage not found: ${BROWSER_APPIMAGE_PATH}")
endif()

# re-run configure whenever the AppImage changes, otherwise a stale hash gets embedded and
# the client refuses to launch a freshly built browser
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BROWSER_APPIMAGE_PATH}")

execute_process(
    COMMAND sh -c "sha256sum '${BROWSER_APPIMAGE_PATH}' | awk '{print \$1}'"
    OUTPUT_VARIABLE BROWSER_APPIMAGE_SHA256
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_VARIABLE _browser_appimage_sha256_err
    RESULT_VARIABLE _browser_appimage_sha256_result
)
if(NOT _browser_appimage_sha256_result EQUAL 0)
    message(FATAL_ERROR "Failed to compute SHA256 for ${BROWSER_APPIMAGE_PATH}: ${_browser_appimage_sha256_err}")
endif()
string(STRIP "${BROWSER_APPIMAGE_SHA256}" BROWSER_APPIMAGE_SHA256)
string(LENGTH "${BROWSER_APPIMAGE_SHA256}" _browser_appimage_sha256_len)
if(NOT _browser_appimage_sha256_len EQUAL 64)
    message(FATAL_ERROR "SHA256 output for ${BROWSER_APPIMAGE_PATH} is invalid: ${BROWSER_APPIMAGE_SHA256}")
endif()

# Releases the browser is downloaded from when lib/ has none or another version (the download
# window, java/tanos/BrowserDownload.java): <url>/download/v<API_VERSION>/darkbot_browser_linux.AppImage
set(BROWSER_RELEASES_URL "https://github.com/do-gamer/do_lib/releases" CACHE STRING
    "GitHub releases page the browser AppImage is downloaded from")

# The download window runs in the bot's JVM: compiled for the bot's Java version, and its class
# file built into the library (defined in the JVM by browser_download.cpp).
find_package(Java 11 REQUIRED COMPONENTS Development)
set(DOWNLOAD_JAVA ${CMAKE_CURRENT_SOURCE_DIR}/java/tanos/BrowserDownload.java)
set(DOWNLOAD_CLASSES ${CMAKE_CURRENT_BINARY_DIR}/java)
set(DOWNLOAD_CLASS_CPP ${CMAKE_CURRENT_BINARY_DIR}/browser_download_class.cpp)
add_custom_command(
    OUTPUT ${DOWNLOAD_CLASS_CPP}
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${DOWNLOAD_CLASSES}
    COMMAND ${Java_JAVAC_EXECUTABLE} --release 11 -encoding UTF-8 -Xlint:all -d ${DOWNLOAD_CLASSES} ${DOWNLOAD_JAVA}
    COMMAND ${CMAKE_COMMAND} -DCLASS_DIR=${DOWNLOAD_CLASSES} -DCLASS=tanos/BrowserDownload
            -DOUTPUT=${DOWNLOAD_CLASS_CPP} -DNAME=browser_download_class -P ${CMAKE_SOURCE_DIR}/cmake/embed_class.cmake
    DEPENDS ${DOWNLOAD_JAVA} ${CMAKE_SOURCE_DIR}/cmake/embed_class.cmake
    COMMENT "Compiling the browser download window"
    VERBATIM
)

# One library for both sides: the JVM loads it (JNI), and the bot client preloads it into the
# browser, where do_lib's part hooks flash.
add_library(${PROJECT_NAME} SHARED
    eu_darkbot_api_DarkTanos.cpp
    bot_client.cpp
    browser_download.cpp
    ${DOWNLOAD_CLASS_CPP}
    proc_util.cpp
    sock_ipc.cpp
    flash_ipc_client.cpp
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    BROWSER_APPIMAGE_SHA256="${BROWSER_APPIMAGE_SHA256}"
    BROWSER_RELEASES_URL="${BROWSER_RELEASES_URL}")

find_package(X11 REQUIRED)
target_include_directories(${PROJECT_NAME} PRIVATE ${X11_INCLUDE_DIR})
target_link_libraries(${PROJECT_NAME} PRIVATE do_lib ${X11_LIBRARIES} ${X11_Xext_LIB} pthread ${CMAKE_DL_LIBS})

target_compile_options(${PROJECT_NAME} PRIVATE -Wall)

# export only the JNI entry points and do_lib's dlopen interposer
target_link_options(${PROJECT_NAME} PRIVATE -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
set_property(TARGET ${PROJECT_NAME} APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
