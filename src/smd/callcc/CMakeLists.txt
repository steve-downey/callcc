include(GNUInstallDirs)

target_sources(
    callcc.callcc
    INTERFACE FILE_SET callcc_callcc_headers TYPE HEADERS FILES call_cc.hpp
)

## Tests
if(CALLCC_ENABLE_TESTING)
    add_executable(call_cc_test)
    target_sources(call_cc_test PRIVATE call_cc.test.cpp)
    target_link_libraries(
        call_cc_test
        PRIVATE callcc.callcc Catch2::Catch2WithMain
    )

    # The test file instantiates more sections than MSVC's default object
    # format holds (C1128).
    if(MSVC)
        target_compile_options(call_cc_test PRIVATE /bigobj)
    endif()

    # Completion-signature template expansion blows up symbol tables; use a
    # high-concurrency linker if one is available.
    if(NOT MSVC)
        foreach(_fw_linker mold lld)
            if(NOT _fw_linker_found)
                find_program(_fw_linker_path NAMES "${_fw_linker}")
                if(_fw_linker_path)
                    string(TOUPPER "${_fw_linker}" _fw_linker_upper)
                    set_target_properties(
                        call_cc_test
                        PROPERTIES LINKER_TYPE "${_fw_linker_upper}"
                    )
                    message(STATUS "call_cc_test: using ${_fw_linker} linker")
                    set(_fw_linker_found TRUE)
                endif()
            endif()
        endforeach()
    endif()

    catch_discover_tests(call_cc_test)

    # The ContT oracle. cont.test.hpp is a test-only header: it is not in the
    # interface header set and is not installed.
    add_executable(cont_test)
    target_sources(cont_test PRIVATE cont.test.cpp)
    target_link_libraries(
        cont_test
        PRIVATE callcc.callcc Catch2::Catch2WithMain
    )
    if(_fw_linker_found)
        set_target_properties(
            cont_test
            PROPERTIES LINKER_TYPE "${_fw_linker_upper}"
        )
    endif()
    catch_discover_tests(cont_test)
endif()
