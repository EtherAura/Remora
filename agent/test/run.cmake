cmake_minimum_required(VERSION 3.20)

find_program(JAVAC javac PATHS ENV PATH NO_DEFAULT_PATH)
find_program(JAVA java PATHS ENV PATH NO_DEFAULT_PATH)

function(check_jdk_tool executable version_pattern)
    execute_process(
        COMMAND "${executable}" -version
        RESULT_VARIABLE result
        OUTPUT_VARIABLE version
        ERROR_VARIABLE version
        TIMEOUT 5)
    if(result STREQUAL "0")
        if(NOT version MATCHES "${version_pattern}")
            message(FATAL_ERROR "No version reported by ${executable}: ${version}")
        endif()
    else()
        string(TOLOWER "${version}" diagnostic)
        # An installed launcher can point at an absent JDK. Match the OpenJDK diagnostic
        # down to the filename, and never treat a timeout or an unrelated failure as a skip.
        if(result MATCHES "^[0-9]+$" AND (diagnostic MATCHES
                "(^|[\r\n])error: could not open [`'\"]?([^\r\n]+/)?jvm[.]cfg['\"]?([\r\n]|$)"
                OR diagnostic MATCHES "(^|[\r\n])[*] invalid (system|user) vm: [^\r\n]+([\r\n]|$)"
                OR diagnostic MATCHES "error while loading shared libraries: lib(jli|jvm)[.]so: cannot open shared object file: no such file or directory([\r\n]|$)"))
            set(jdk_unavailable TRUE PARENT_SCOPE)
        else()
            message(FATAL_ERROR "Version probe failed for ${executable} (${result}): ${version}")
        endif()
    endif()
endfunction()

if(NOT JAVA OR NOT JAVAC)
    message("REMORA_AGENT_WATCHDOG_JDK_UNAVAILABLE")
    return()
endif()
set(jdk_version "[0-9]+([.][0-9]+)*([-+_][0-9A-Za-z.+_-]+)?")
check_jdk_tool("${JAVA}" "(^|[\r\n])(openjdk|java) version \"${jdk_version}\"([ \r\n]|$)")
check_jdk_tool("${JAVAC}" "(^|[\r\n])javac ${jdk_version}([\r\n]|$)")
if(jdk_unavailable)
    message("REMORA_AGENT_WATCHDOG_JDK_UNAVAILABLE")
    return()
endif()

# Use fresh classes even after a previous successful run in this build tree.
if(IS_SYMLINK "${TEST_CLASSES}")
    message(FATAL_ERROR "Refusing a symlink for watchdog test output")
endif()
string(RANDOM LENGTH 16 run_id)
set(classes "${TEST_CLASSES}/${run_id}")
file(MAKE_DIRECTORY "${classes}")
execute_process(
    COMMAND "${JAVAC}" -d "${classes}"
        "${AGENT_DIR}/src/com/remora/agent/EncoderWatchdog.java"
        "${AGENT_DIR}/test/EncoderWatchdogTest.java"
    RESULT_VARIABLE compile_result)
if(NOT compile_result STREQUAL "0" OR NOT EXISTS "${classes}/com/remora/agent/EncoderWatchdogTest.class")
    file(REMOVE_RECURSE "${classes}")
    message(FATAL_ERROR "Encoder watchdog test compilation failed (${compile_result})")
endif()
execute_process(
    COMMAND "${JAVA}" -ea -cp "${classes}" com.remora.agent.EncoderWatchdogTest
    OUTPUT_VARIABLE test_output OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE test_result)
file(REMOVE_RECURSE "${classes}")
if(NOT test_result STREQUAL "0" OR NOT test_output STREQUAL "Encoder watchdog assertions passed")
    message(FATAL_ERROR "Encoder watchdog test failed (${test_result}): ${test_output}")
endif()
message(STATUS "${test_output}")
