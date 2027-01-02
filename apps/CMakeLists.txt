# Whether the programs work on one library of saved systems, scan lists, decryption profiles and settings: 0 no, 1 yes, 2
# only on one that is there or was there. One number for both; a program's main file alone reads it, as DSD_APP_LIBRARY.
# This has another name, since build folders are kept: one from before the switch has the 0 of then under that.
set(DSD_SHARED_LISTS
    1
    CACHE STRING
    "The library that the programs share: 0 off, 1 on, 2 makes no first one"
)
mark_as_advanced(DSD_SHARED_LISTS)
add_subdirectory(dsd-cli)
if(DSD_ENABLE_QT_UI AND NOT ANDROID)
    add_subdirectory(dsd-gui)
endif()
