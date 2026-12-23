# Check that the rootd compile-time ALLPLAY_SCHEDULE_OFFSET still matches
# the symbol table of the allplay_sched4.so that was just linked.
if(NOT DEFINED ALLPLAY_NM OR NOT DEFINED ALLPLAY_LIBRARY OR NOT DEFINED ALLPLAY_SCHEDULE_OFFSET)
    message(FATAL_ERROR "VerifyAppBoxSchedule requires ALLPLAY_NM, ALLPLAY_LIBRARY and ALLPLAY_SCHEDULE_OFFSET")
endif()

execute_process(
    COMMAND "${ALLPLAY_NM}" -D --defined-only "${ALLPLAY_LIBRARY}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE output ERROR_VARIABLE error)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "nm failed while checking allplay_sched4.so: ${error}")
endif()

set(actual "")
string(REPLACE "\n" ";" lines "${output}")
foreach(line IN LISTS lines)
    if(line MATCHES "^([0-9a-fA-F]+) [A-Za-z] allplay_schedule$")
        set(actual "${CMAKE_MATCH_1}")
    endif()
endforeach()
if(actual STREQUAL "")
    message(FATAL_ERROR "allplay_schedule is not exported by ${ALLPLAY_LIBRARY}")
endif()
math(EXPR got "0x${actual}")
math(EXPR expected "${ALLPLAY_SCHEDULE_OFFSET}")
if(NOT got EQUAL expected)
    message(FATAL_ERROR
        "allplay_schedule offset changed: ${ALLPLAY_LIBRARY} has 0x${actual}, "
        "but ALLPLAY_SCHEDULE_OFFSET=${ALLPLAY_SCHEDULE_OFFSET}. "
        "Update cmake/qtcar.appbox, then rebuild allplay-rootd.")
endif()
