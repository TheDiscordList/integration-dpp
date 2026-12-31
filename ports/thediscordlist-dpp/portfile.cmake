vcpkg_check_linkage(ONLY_STATIC_LIBRARY)

vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO TheDiscordList/integration-dpp
    REF "v${VERSION}"
    SHA512 0052a671755411d62a9b999b0ca231aa2bd2cc57781119cecb25b72bef1b634c00861a73e2f9681fbad56b68423838ca52e93a1cbb1e4632092da36b651e1f4a
    HEAD_REF main
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DTHEDISCORDLIST_DPP_BUILD_TESTS=OFF
        -DTHEDISCORDLIST_DPP_INSTALL=ON
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/thediscordlist-dpp)

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

file(INSTALL "${CMAKE_CURRENT_LIST_DIR}/usage" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
