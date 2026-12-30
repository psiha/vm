# Builds TARGET in BUILD_DIR and passes only if the build fails because the
# program defines a function of psi::vm::memory a second time. The linker's
# message alone is not enough: a linker can print it and still link.
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config "${CONFIG}" --target "${TARGET}"
    RESULT_VARIABLE result
    OUTPUT_VARIABLE output
    ERROR_VARIABLE  output
)
message( "${output}" )
if ( result EQUAL 0 )
    message( FATAL_ERROR "${TARGET} was built, although it defines only some of the functions." )
endif()
if ( NOT output MATCHES "(duplicate symbol|multiple definition)[^\n]*memory(::|8)allocate|memory::allocate[^\n]*already defined" )
    message( FATAL_ERROR "The build failed, but not with a second definition of the functions." )
endif()
