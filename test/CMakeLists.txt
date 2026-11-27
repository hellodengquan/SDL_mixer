# CMake script for building SDL_mixer tests

set(CMAKE_POSITION_INDEPENDENT_CODE OFF)

set(RESOURCE_FILES
)

function(add_sdl_mixer_test_executable TARGET)
    add_executable(${TARGET} ${ARGN})
    if("c_std_99" IN_LIST CMAKE_C_COMPILE_FEATURES)
      target_compile_features(${TARGET} PRIVATE c_std_99)
    endif()
    target_compile_definitions(${TARGET}
        PRIVATE
            $<TARGET_PROPERTY:${sdl3_mixer_target_name},COMPILE_DEFINITIONS>
    )
    sdl_add_warning_options(${TARGET} WARNING_AS_ERROR ${SDLMIXER_WERROR})
    target_link_libraries(${TARGET} PRIVATE SDL3_mixer::SDL3_mixer SDL3::SDL3)

    if(SDLMIXER_TESTS_INSTALL)
        install(
            TARGETS ${TARGET}
            DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/installed-tests/${PROJECT_NAME}"
        )
        if(MSVC)
            SDL_install_pdb("${TARGET}" "${CMAKE_INSTALL_LIBEXECDIR}/installed-tests/${PROJECT_NAME}")
        endif()
    endif()
endfunction()

add_sdl_mixer_test_executable(testaudiodecoder testaudiodecoder.c)
add_sdl_mixer_test_executable(testmixer testmixer.c)
add_sdl_mixer_test_executable(testspatialization testspatialization.c)
add_sdl_mixer_test_executable(testwavclip testwavclip.c)

# Headless integration test: decode WAV clips through the mixer into memory.
# The fixtures live in test/wavclip; run with the project root as working dir
# so the default relative path resolves, and pass the absolute directory so
# the test is location-independent when registered with CTest.
add_test(
    NAME testwavclip
    COMMAND testwavclip "${CMAKE_CURRENT_SOURCE_DIR}/wavclip"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

if(SDLMIXER_TESTS_INSTALL)
    install(
        FILES ${RESOURCE_FILES}
        DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/installed-tests/${PROJECT_NAME}"
    )
    install(
        DIRECTORY wavclip
        DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/installed-tests/${PROJECT_NAME}"
        FILES_MATCHING PATTERN "*.wav"
    )
endif()
