# llm_gateway：基于 droplet 纯协议层组合构建的 LLM 调度网关（单向依赖 droplet）。
find_package(Threads REQUIRED)

# 收集网关业务库源文件（排除入口 main.cc）；新增文件后重新配置自动加入构建。
file(GLOB_RECURSE LLM_GATEWAY_LIB_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)
list(REMOVE_ITEM LLM_GATEWAY_LIB_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc"
)
list(SORT LLM_GATEWAY_LIB_SOURCES)

if(LLM_GATEWAY_LIB_SOURCES)
    redefine_file_macro("${LLM_GATEWAY_LIB_SOURCES}")
    add_library(llm_gateway_core STATIC ${LLM_GATEWAY_LIB_SOURCES})
    target_include_directories(llm_gateway_core PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(llm_gateway_core PUBLIC
        droplet
        droplet_options
        Threads::Threads
    )
else()
    # 脚手架阶段尚无库源文件时，先以 INTERFACE 目标暴露头文件路径与依赖边界。
    add_library(llm_gateway_core INTERFACE)
    target_include_directories(llm_gateway_core INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(llm_gateway_core INTERFACE
        droplet
        droplet_options
        Threads::Threads
    )
endif()

# 网关可执行程序输出到源码树的 bin/llm_gateway 目录。
set(LLM_GATEWAY_BIN_DIR "${PROJECT_SOURCE_DIR}/bin/llm_gateway")

add_executable(llm_gateway "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc")
redefine_file_macro("${CMAKE_CURRENT_SOURCE_DIR}/src/main.cc")
target_link_libraries(llm_gateway PRIVATE llm_gateway_core)
set_target_properties(llm_gateway PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${LLM_GATEWAY_BIN_DIR}"
)
foreach(CONFIG IN LISTS CMAKE_CONFIGURATION_TYPES)
    string(TOUPPER "${CONFIG}" CONFIG_UPPER)
    set_target_properties(llm_gateway PROPERTIES
        "RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER}" "${LLM_GATEWAY_BIN_DIR}"
    )
endforeach()

