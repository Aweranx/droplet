# 自动收集 tests/llm_gateway_test 下的 GoogleTest 源文件。
file(GLOB LLM_GATEWAY_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp"
)
list(SORT LLM_GATEWAY_TEST_SOURCES)

if(NOT LLM_GATEWAY_TEST_SOURCES)
    return()
endif()

redefine_file_macro("${LLM_GATEWAY_TEST_SOURCES}")
include(GoogleTest)

foreach(TEST_SOURCE IN LISTS LLM_GATEWAY_TEST_SOURCES)
    get_filename_component(TEST_NAME "${TEST_SOURCE}" NAME_WE)

    if(TARGET "${TEST_NAME}")
        message(FATAL_ERROR "Cannot create gateway test target '${TEST_NAME}': target already exists")
    endif()

    add_executable("${TEST_NAME}" "${TEST_SOURCE}")
    target_compile_definitions("${TEST_NAME}" PRIVATE
        LLM_GATEWAY_SAMPLE_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/../../etc/llm_gateway.yml"
    )
    target_link_libraries("${TEST_NAME}" PRIVATE
        llm_gateway_core
        GTest::gtest_main
        Threads::Threads
    )
    set_target_properties("${TEST_NAME}" PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${DROPLET_TEST_OUTPUT_DIRECTORY}"
    )
    foreach(CONFIG IN LISTS CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${CONFIG}" CONFIG_UPPER)
        set_target_properties("${TEST_NAME}" PROPERTIES
            "RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER}" "${DROPLET_TEST_OUTPUT_DIRECTORY}"
        )
    endforeach()

    gtest_discover_tests("${TEST_NAME}")
endforeach()
