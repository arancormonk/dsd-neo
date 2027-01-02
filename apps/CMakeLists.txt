# Whether the programs work on one library of saved systems, scan lists, decryption profiles and settings: 0 no, 1 yes, 2
# only on one that is there or was there. A program's main file alone reads it.
set(DSD_APP_LIBRARY
    0
    CACHE STRING
    "The library that the programs share: 0 off, 1 on, 2 makes no first one"
)
mark_as_advanced(DSD_APP_LIBRARY)
add_subdirectory(dsd-cli)
if(DSD_ENABLE_QT_UI AND NOT ANDROID)
    add_subdirectory(dsd-gui)
endif()
