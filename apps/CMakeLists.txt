add_subdirectory(dsd-cli)
if(DSD_ENABLE_QT_UI AND NOT ANDROID)
    add_subdirectory(dsd-gui)
endif()
