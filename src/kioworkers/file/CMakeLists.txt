include(ConfigureChecks.cmake)

kcoreaddons_add_plugin(kio_file INSTALL_NAMESPACE "kf6/kio")

if(WIN32)
    target_sources(kio_file PRIVATE
        file.cpp
        file_win.cpp
    )
else()
    target_sources(kio_file PRIVATE
        file.cpp
        file_unix.cpp
        file_unix_copy.cpp
        fdreceiver.cpp
    )
endif()

# io_uring, through liburing, is optional. The listing code using it fills in struct statx.
if(CMAKE_SYSTEM_NAME MATCHES "Linux" AND HAVE_STATX)
    find_package(PkgConfig)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBURING IMPORTED_TARGET liburing)
    endif()
endif()
set(HAVE_LIBURING ${LIBURING_FOUND})

check_include_files(sys/xattr.h HAVE_SYS_XATTR_H)

configure_file(config-kioworker-file.h.in ${CMAKE_CURRENT_BINARY_DIR}/config-kioworker-file.h)

configure_file(config-stat-unix.h.in ${CMAKE_CURRENT_BINARY_DIR}/config-stat-unix.file.h)

ecm_qt_export_logging_category(
    IDENTIFIER KIO_FILE
    CATEGORY_NAME kf.kio.workers.file
    OLD_CATEGORY_NAMES kf5.kio.kio_file kf.kio.slaves.file
    DESCRIPTION "kiofile (KIO)"
    EXPORT KIO
)

target_link_libraries(kio_file KF6::KIOCore KF6::I18n KF6::ConfigCore ${DBUS_LIB} Qt6::Network)

if (HAIKU)
  # for accept, recvmsg, socket, bind and listen (network)
  # for fsetxattr (gnu)
  target_link_libraries(kio_file gnu network)
endif ()


if(ACL_FOUND)
   target_link_libraries(kio_file ${ACL_LIBS})
endif()

if(LIBURING_FOUND)
   target_sources(kio_file PRIVATE file_unix_list_uring.cpp)
   target_link_libraries(kio_file PkgConfig::LIBURING)
endif()
