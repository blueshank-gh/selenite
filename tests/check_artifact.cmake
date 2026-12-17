if(NOT DEFINED ARTIFACT)
    message(FATAL_ERROR "ARTIFACT was not provided")
endif()

if(NOT EXISTS "${ARTIFACT}")
    message(FATAL_ERROR "Missing build artifact: ${ARTIFACT}")
endif()

message(STATUS "Found ${ARTIFACT}")
