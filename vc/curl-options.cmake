if(PORT STREQUAL "curl")
    # The original Windows frontend already compiles its own incompatible zlib.
    list(APPEND VCPKG_HASH_ADDITIONAL_FILES "${CMAKE_CURRENT_LIST_FILE}")
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_ZLIB=OFF)
    foreach(protocol DICT FILE FTP GOPHER IMAP IPFS MQTT POP3 RTSP SMTP TELNET TFTP)
        list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS "-DCURL_DISABLE_${protocol}=ON")
    endforeach()
endif()
