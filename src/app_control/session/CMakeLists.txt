# What a session start is made of, without Qt and without the engine: a program that only builds a start's arguments
# links this and not dsd-neo_app_control.
add_library(dsd-neo_session_plan STATIC)

target_sources(
    dsd-neo_session_plan
    PRIVATE
        argv_structure.cpp
        extra_gates.cpp
        option_walk.cpp
        receiver_fields.cpp
        scan_args.cpp
        scan_protocols.cpp
        scan_rules.cpp
        scan_targets.cpp
        session_message.cpp
        start_args.cpp
        start_checks.cpp
        system_fields.cpp
        text_rules.cpp
)

target_include_directories(
    dsd-neo_session_plan
    PUBLIC ${PROJECT_SOURCE_DIR}/include
)

target_link_libraries(
    dsd-neo_session_plan
    PUBLIC dsd-neo_core dsd-neo_runtime dsd-neo_platform
    PRIVATE dsd-neo_warnings
)

# A typed number that is infinite or too small to tell from zero is refused, and the hang time is rounded from the exact
# value: IEEE semantics even when the global fast-math option is on.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(dsd-neo_session_plan PRIVATE -fno-fast-math)
elseif(MSVC)
    target_compile_options(dsd-neo_session_plan PRIVATE /fp:precise)
endif()
