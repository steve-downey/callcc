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

    # Completion-signature templates produce large symbol tables. Prefer LLD
    # when the compiler driver can use it.
    if(NOT MSVC AND NOT CMAKE_LINKER_TYPE AND CMAKE_CXX_USING_LINKER_LLD)
        include(CheckLinkerFlag)
        check_linker_flag(
            CXX
            "${CMAKE_CXX_USING_LINKER_LLD}"
            CALLCC_CAN_LINK_WITH_LLD
        )
        if(CALLCC_CAN_LINK_WITH_LLD)
            set_property(TARGET call_cc_test PROPERTY LINKER_TYPE LLD)
        endif()
    endif()

    catch_discover_tests(call_cc_test)
endif()
