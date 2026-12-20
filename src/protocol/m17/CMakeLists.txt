add_library(dsd-neo_proto_m17 STATIC)

target_sources(
    dsd-neo_proto_m17
    PRIVATE
        m17_algorithms.c
        m17_tables.c
        m17_parse.c
        m17_confirm.c
        m17_call_end.c
        m17.c
)

target_include_directories(
    dsd-neo_proto_m17
    PUBLIC ${PROJECT_SOURCE_DIR}/include
    PRIVATE ${PROJECT_SOURCE_DIR}/src/dsp ${_PUBLIC_INCLUDES}
)

target_link_libraries(
    dsd-neo_proto_m17
    PUBLIC
        dsd-neo_runtime
        dsd-neo_fec
        dsd-neo_crypto
        dsd-neo_core
        dsd-neo_feature_radio
        dsd-neo_feature_rtlsdr
        dsd-neo_feature_codec2
)

# The stream and BERT frames decode with the convolutional decoder in the NXDN library (nxdn_convolution.h).
target_link_libraries(
    dsd-neo_proto_m17
    PRIVATE dsd-neo_dsp dsd-neo_proto_nxdn dsd-neo_warnings
)
