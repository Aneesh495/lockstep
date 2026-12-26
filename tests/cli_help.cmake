function(expect_help command)
    execute_process(
        COMMAND "${command}" --help
        RESULT_VARIABLE result
        OUTPUT_VARIABLE output
        ERROR_VARIABLE error
        TIMEOUT 3)
    if(NOT result STREQUAL "0" OR NOT output MATCHES "Usage:")
        message(FATAL_ERROR "Expected help for ${command}. Got ${result}: ${output} ${error}")
    endif()
endfunction()

expect_help("${EXCHANGE}")
expect_help("${CLIENT}")
expect_help("${REPLAY}")
