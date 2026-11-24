# macos specific target definitions

if (SUNSHINE_BUILD_HOMEBREW)
    target_link_options(sunshine PRIVATE LINKER:-sectcreate,__TEXT,__info_plist,${APPLE_PLIST_FILE})
else()
    # .app build
    set_target_properties(sunshine PROPERTIES
            OUTPUT_NAME "${SUNSHINE_MACOS_APP_NAME}"
            MACOSX_BUNDLE_BUNDLE_NAME "${SUNSHINE_MACOS_APP_NAME}"
            MACOSX_BUNDLE_GUI_IDENTIFIER "${SUNSHINE_MACOS_BUNDLE_ID}"
            MACOSX_BUNDLE_INFO_PLIST "${APPLE_PLIST_FILE}"
            MACOSX_BUNDLE_ICON_FILE "sunshine.icns"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")

    # Populate bundle resources in the build tree for local runs.
    set(_bundle_resources_dir "$<TARGET_FILE_DIR:sunshine>/../Resources")
    add_custom_command(TARGET sunshine POST_BUILD
            COMMENT "Copying bundle resources to build tree"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bundle_resources_dir}"
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_BINARY_DIR}/assets" "${_bundle_resources_dir}/assets"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${PROJECT_SOURCE_DIR}/src_assets/macos/build/sunshine.icns"
                    "${_bundle_resources_dir}/sunshine.icns"
            VERBATIM)

    # A relink leaves only the linker's ad-hoc signature, which does not bind Info.plist or resources.
    add_custom_command(TARGET sunshine POST_BUILD
            COMMENT "Signing app bundle in build tree"
            COMMAND /usr/bin/codesign --force --sign "${SUNSHINE_CODESIGN_IDENTITY}"
                    --entitlements "${APPLE_ENTITLEMENTS_FILE}" "$<TARGET_BUNDLE_DIR:sunshine>"
            VERBATIM)

    include(${CMAKE_MODULE_PATH}/targets/macos_virtual_mic.cmake)
endif()

# Tell linker to dynamically load these symbols at runtime, in case they're unavailable:
target_link_options(sunshine PRIVATE -Wl,-U,_CGPreflightScreenCaptureAccess -Wl,-U,_CGRequestScreenCaptureAccess)
