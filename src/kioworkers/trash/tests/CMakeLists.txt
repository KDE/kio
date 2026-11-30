include_directories( ${CMAKE_CURRENT_SOURCE_DIR}/.. )

include(ECMAddTests)

if(WIN32)
    # testtrash exercises the Unix trash layout (info/ and files/) and does not build
    # on Windows. Only the recycle-bin worker test runs here; it drives the worker
    # against the real Windows trash, so it stops itself when the trash is not empty.
    ecm_add_test(kiotrashwintest.cpp
        TEST_NAME kiotrashwintest
        LINK_LIBRARIES KF6::KIOCore KF6::I18n Qt6::Test shell32
    )
    return()
endif()

########### next target ###############

ecm_add_test(testtrash.cpp
    TEST_NAME testtrash
    LINK_LIBRARIES
        trash_common_unix
        Qt6::Test
)

# other tests like dropjob and fileundomanager use the trash in ~/.qttest, which this test cleans up
set_tests_properties(kioworkers-testtrash PROPERTIES RUN_SERIAL TRUE)
