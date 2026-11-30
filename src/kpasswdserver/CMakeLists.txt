find_package(KF6Wallet ${KF_DEP_VERSION})

# tell what is missing without wallet
set_package_properties(KF6Wallet PROPERTIES DESCRIPTION "Safe desktop-wide storage for passwords"
                       TYPE OPTIONAL
                       PURPOSE "Required to have permanent storage of passwords for kpasswdserver"
                      )

if (KF6Wallet_FOUND)
    add_definitions(-DHAVE_KF6WALLET)
    set(WALLET_LIB KF6::Wallet)
endif()

if(BUILD_TESTING)
    add_subdirectory(autotests)
endif()

# The server and its D-Bus adaptor, which the module and the test share.
add_library(kpasswdserver_common STATIC)
set_target_properties(kpasswdserver_common PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(kpasswdserver_common_dbus_SRCS)
qt_add_dbus_adaptor(kpasswdserver_common_dbus_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/../core/org.kde.KPasswdServer.xml kpasswdserver.h KPasswdServer)

target_sources(kpasswdserver_common PRIVATE
    ${kpasswdserver_common_dbus_SRCS}
    kpasswdserver.cpp
)
target_include_directories(kpasswdserver_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(kpasswdserver_common PUBLIC
   KF6::DBusAddons    # KDED Module
   ${DBUS_LIB}
   KF6::KIOCore
   KF6::WidgetsAddons # KPasswordDialog
   KF6::I18n
   KF6::WindowSystem
   ${WALLET_LIB}
)

kcoreaddons_add_plugin(kiod_kpasswdserver
    INSTALL_NAMESPACE "kf6/kiod"
)
set_target_properties(kiod_kpasswdserver PROPERTIES
    OUTPUT_NAME kpasswdserver
)

target_sources(kiod_kpasswdserver PRIVATE
    kiod_kpasswdserver.cpp
)

ecm_qt_export_logging_category(
    IDENTIFIER category
    CATEGORY_NAME kf.kio.kpasswdserver
    OLD_CATEGORY_NAMES org.kde.kio.kpasswdserver
    DESCRIPTION "KPasswdServer (KIO)"
    EXPORT KIO
)

target_link_libraries(kiod_kpasswdserver
   kpasswdserver_common
)

kdbusaddons_generate_dbus_service_file(kiod6 org.kde.kpasswdserver6 ${KDE_INSTALL_FULL_LIBEXECDIR_KF})
