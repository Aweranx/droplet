find_package(Threads REQUIRED)

set(LLM_GATEWAY_SOURCES
    src/router/conversation_registry.cc
    src/auth/auth_service.cc
    src/auth/user_store.cc
    src/auth/mysql_user_store.cc
    src/backend/backend_registry.cc
    src/config/gateway_config.cc
    src/middleware/middleware.cc
    src/proxy/forward.cc
    src/proxy/control_plane.cc
    src/proxy/gateway_proxy.cc
    src/router/kv_prefix_router.cc
    src/router/prefix_extractor.cc
    src/transport/droplet_adapter.cc
)
list(TRANSFORM LLM_GATEWAY_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
redefine_file_macro("${LLM_GATEWAY_SOURCES}")
add_library(llm_gateway_core STATIC ${LLM_GATEWAY_SOURCES})
target_include_directories(llm_gateway_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(llm_gateway_core PUBLIC cxx_std_23)
target_link_libraries(llm_gateway_core
    PUBLIC droplet_options Threads::Threads
    PRIVATE droplet rapidjson::rapidjson yaml-cpp::yaml-cpp
)

set(LLM_GATEWAY_BIN_DIR "${PROJECT_SOURCE_DIR}/bin/llm_gateway")
add_executable(llm_gateway "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc")
redefine_file_macro("${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc")
target_link_libraries(llm_gateway PRIVATE llm_gateway_core droplet)
set_target_properties(llm_gateway PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${LLM_GATEWAY_BIN_DIR}")
foreach(CONFIG IN LISTS CMAKE_CONFIGURATION_TYPES)
    string(TOUPPER "${CONFIG}" CONFIG_UPPER)
    set_target_properties(llm_gateway PROPERTIES
        "RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER}" "${LLM_GATEWAY_BIN_DIR}"
    )
endforeach()
