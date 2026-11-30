include(ECMAddTests)

set(ECM_TEST_NAME_PREFIX "kpasswdserver-")

ecm_add_test(
    kpasswdservertest.cpp
    TEST_NAME kpasswdservertest
    LINK_LIBRARIES
        kpasswdserver_common
        Qt6::Test
)
