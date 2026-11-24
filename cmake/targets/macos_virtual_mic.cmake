# macOS virtual microphone CoreAudio HAL plugin

set(SUNSHINE_VMIC_FACTORY_UUID "55BC1169-BE5B-48CA-954B-880BA0BCA7FF")
set(SUNSHINE_VMIC_FACTORY_FUNCTION "SunshineVirtualMic_Create")

# Read bundle identity from the header shared with the plugin source so the two cannot drift.
set(_vmic_ids_header "${CMAKE_SOURCE_DIR}/src/platform/macos/virtual_mic_ids.h")
file(STRINGS "${_vmic_ids_header}" _vmic_defines REGEX "^#define SUNSHINE_VMIC_[A-Z_]+ \"[^\"]*\"$")
foreach(_vmic_define IN LISTS _vmic_defines)
    string(REGEX REPLACE "^#define (SUNSHINE_VMIC_[A-Z_]+) \"([^\"]*)\"$" "\\1" _vmic_name "${_vmic_define}")
    string(REGEX REPLACE "^#define (SUNSHINE_VMIC_[A-Z_]+) \"([^\"]*)\"$" "\\2" _vmic_value "${_vmic_define}")
    set(${_vmic_name} "${_vmic_value}")
endforeach()
foreach(_vmic_required SUNSHINE_VMIC_BUNDLE_ID SUNSHINE_VMIC_BUNDLE_NAME SUNSHINE_VMIC_DEVICE_NAME)
    if(NOT DEFINED ${_vmic_required})
        message(FATAL_ERROR "${_vmic_required} is not defined in ${_vmic_ids_header}")
    endif()
endforeach()
get_filename_component(SUNSHINE_VMIC_EXECUTABLE "${SUNSHINE_VMIC_BUNDLE_NAME}" NAME_WE)

set(_vmic_plist "${CMAKE_CURRENT_BINARY_DIR}/virtual_mic/Info.plist")
configure_file("${CMAKE_SOURCE_DIR}/src/platform/macos/virtual_mic_driver/Info.plist.in" "${_vmic_plist}" @ONLY)

add_library(sunshine_virtual_mic MODULE
        "${CMAKE_SOURCE_DIR}/src/platform/macos/virtual_mic_driver/driver.c"
        "${CMAKE_SOURCE_DIR}/src/platform/macos/virtual_mic_driver/loopback_ring.c")
set_target_properties(sunshine_virtual_mic PROPERTIES
        BUNDLE TRUE
        BUNDLE_EXTENSION driver
        OUTPUT_NAME "${SUNSHINE_VMIC_EXECUTABLE}"
        MACOSX_BUNDLE_INFO_PLIST "${_vmic_plist}"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
        C_STANDARD 17
        C_STANDARD_REQUIRED ON
        C_VISIBILITY_PRESET hidden)
target_include_directories(sunshine_virtual_mic PRIVATE "${CMAKE_SOURCE_DIR}")
target_compile_options(sunshine_virtual_mic PRIVATE ${SUNSHINE_COMPILE_OPTIONS})
target_link_libraries(sunshine_virtual_mic PRIVATE
        "-framework CoreAudio"
        "-framework CoreFoundation")

# coreaudiod refuses to load an unsigned plugin, so sign it as part of the build.
add_custom_command(TARGET sunshine_virtual_mic POST_BUILD
        COMMENT "Signing virtual microphone plugin"
        COMMAND /usr/bin/codesign --force --sign "${SUNSHINE_CODESIGN_IDENTITY}" "$<TARGET_BUNDLE_DIR:sunshine_virtual_mic>"
        VERBATIM)

# Embed the plugin so the app can install it from its own bundle.
add_dependencies(sunshine sunshine_virtual_mic)
add_custom_command(TARGET sunshine_virtual_mic POST_BUILD
        COMMENT "Copying virtual microphone plugin to build tree"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bundle_resources_dir}"
        COMMAND "${CMAKE_COMMAND}" -E remove_directory "${_bundle_resources_dir}/${SUNSHINE_VMIC_BUNDLE_NAME}"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
                "$<TARGET_BUNDLE_DIR:sunshine_virtual_mic>" "${_bundle_resources_dir}/${SUNSHINE_VMIC_BUNDLE_NAME}"
        VERBATIM)

# Changing the bundle's resources invalidates the app signature. When only the plugin was rebuilt, sign the existing app again.
add_custom_command(TARGET sunshine_virtual_mic POST_BUILD
        COMMENT "Re-signing app bundle in build tree"
        COMMAND /bin/sh -c [=[test -f "$1" || exit 0; exec /usr/bin/codesign --force --sign "$2" --entitlements "$3" "$4"]=]
                sh "$<TARGET_FILE_DIR:sunshine>/${SUNSHINE_MACOS_APP_NAME}" "${SUNSHINE_CODESIGN_IDENTITY}" "${APPLE_ENTITLEMENTS_FILE}" "$<TARGET_BUNDLE_DIR:sunshine>"
        VERBATIM)
