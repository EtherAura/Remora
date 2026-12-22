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
        string(STRIP "${version}" diagnostic)
        string(TOLOWER "${diagnostic}" diagnostic)
        # The launcher may echo options inherited from the environment before loading the VM.
        string(REGEX REPLACE "^((note: )?picked up (jdk_java_options|java_tool_options|_java_options):[^\r\n]*[\r\n]+)+"
            "" diagnostic "${diagnostic}")
        # A missing JDK must explain the whole failure. A matching line alongside an
        # unrelated error, or a launcher that timed out, is still a failed probe.
        if(result MATCHES "^[0-9]+$" AND (diagnostic MATCHES
                "^error: could not open [`'\"]?([^\r\n]+/)?jvm[.]cfg['\"]?$"
                OR diagnostic MATCHES "^([*] home for vm [^\r\n]+ does not exist: [^\r\n]+[\r\n]+)?[*] invalid (system|user) vm: [^\r\n]+$"
                OR diagnostic MATCHES "^(([^\r\n]+/)?javac?: )?error while loading shared libraries: lib(jli|jvm)[.]so: cannot open shared object file: no such file or directory$"))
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
set(jdk_version "[1-9][0-9]*([.][0-9]+)*([-+_][0-9A-Za-z]+([.+_-][0-9A-Za-z]+)*)?")
# The runtime can append the release date and LTS designation on the version line.
set(release_date "[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]")
check_jdk_tool("${JAVA}" "(^|[\r\n])(openjdk|java) version \"${jdk_version}\"( ${release_date})?( LTS)?([\r\n]|$)")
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
        "${AGENT_DIR}/src/com/remora/agent/ControlMessage.java"
        "${AGENT_DIR}/src/com/remora/agent/ControlReader.java"
        "${AGENT_DIR}/src/com/remora/agent/Records.java"
        "${AGENT_DIR}/test/ControlReaderTest.java"
        "${AGENT_DIR}/src/com/remora/agent/CpuFrameInput.java"
        "${AGENT_DIR}/src/com/remora/agent/EncoderWatchdog.java"
        "${AGENT_DIR}/src/com/remora/agent/EncoderInputMode.java"
        "${AGENT_DIR}/test/EncoderWatchdogTest.java"
    RESULT_VARIABLE compile_result)
if(NOT compile_result STREQUAL "0" OR NOT EXISTS "${classes}/com/remora/agent/EncoderWatchdogTest.class")
    file(REMOVE_RECURSE "${classes}")
    message(FATAL_ERROR "Encoder watchdog test compilation failed (${compile_result})")
endif()
execute_process(
    COMMAND "${JAVA}" -ea -cp "${classes}" com.remora.agent.ControlReaderTest
    RESULT_VARIABLE control_result)
if(NOT control_result STREQUAL "0")
    file(REMOVE_RECURSE "${classes}")
    message(FATAL_ERROR "Control reader test failed (${control_result})")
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
