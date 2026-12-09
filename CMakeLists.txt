cmake_minimum_required(VERSION 3.16)

project(remotelisten LANGUAGES C)

add_executable(remotelisten main.c hmac_sha256.c)
set_property(TARGET remotelisten PROPERTY C_STANDARD 11)
set_property(TARGET remotelisten PROPERTY C_STANDARD_REQUIRED ON)
set_property(TARGET remotelisten PROPERTY C_EXTENSIONS OFF)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(remotelisten PRIVATE -Wall -Wextra -Wpedantic)
endif()

target_link_libraries(remotelisten PRIVATE uv)

include(CTest)
if(BUILD_TESTING)
    find_package(Python3 3.7 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME remotelisten.integration
                 COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration.py"
                         "$<TARGET_FILE:remotelisten>")
        set_tests_properties(remotelisten.integration PROPERTIES TIMEOUT 60)
    endif()
endif()
