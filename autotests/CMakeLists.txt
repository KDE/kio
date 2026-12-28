remove_definitions(-DQT_NO_CAST_FROM_ASCII)
remove_definitions(-DQT_NO_CAST_FROM_BYTEARRAY)

include(ECMAddTests)

find_package(Qt6Widgets REQUIRED)

########### unittests ###############

add_subdirectory(http)

find_package(Qt6Concurrent ${REQUIRED_QT_VERSION} REQUIRED NO_MODULE)

set(ECM_TEST_NAME_PREFIX "kiocore-")

ecm_add_test(
    metadatatest.cpp
    LINK_LIBRARIES KF6::KIOCore Qt6::Test
)

set(kacltest_SRC)
if (ACL_FOUND)
    set (kacltest_SRC kacltest.cpp)
endif()

ecm_add_tests(
 ${kacltest_SRC}
 kcoredirlistershutdowntest.cpp
 listdirtest.cpp
 kmountpointtest.cpp
 upurltest.cpp
 dataprotocoltest.cpp
 jobremotetest.cpp
 kprotocolinfotest.cpp
 globaltest.cpp
 mimetypefinderjobtest.cpp
 threadtest.cpp
 workercanceltest.cpp
 copyjobfreespacetest.cpp
 udsentrytest.cpp
 urlutiltest.cpp
 batchrenamejobtest.cpp
 ksambasharetest.cpp
 filefiltertest.cpp
 LINK_LIBRARIES KF6::KIOCore KF6::I18n KF6::ConfigCore KF6::Service Qt6::Test Qt6::Network Qt6::Xml
)

# faultfs, a FUSE filesystem that delays or fails some requests. A test links faultfsmount and
# mounts it with FaultFsMount, see faultfsmount.h.
if(CMAKE_SYSTEM_NAME MATCHES "Linux|FreeBSD")
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(FUSE3 QUIET IMPORTED_TARGET fuse3)
  endif()
  if(TARGET PkgConfig::FUSE3)
    add_executable(faultfs faultfs.cpp)
    target_link_libraries(faultfs PkgConfig::FUSE3)
    set_target_properties(faultfs PROPERTIES AUTOMOC OFF DISABLE_PRECOMPILE_HEADERS ON)
    add_library(faultfsmount INTERFACE)
    target_compile_definitions(faultfsmount INTERFACE FAULTFS_EXECUTABLE="$<TARGET_FILE:faultfs>")
    add_dependencies(faultfsmount faultfs)
  endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  ecm_add_test(readdirtest.cpp LINK_LIBRARIES KF6::KIOCore Qt6::Test ${CMAKE_DL_LIBS})
  # The test replaces readdir(), and the file worker loaded at run time has to see it.
  set_target_properties(readdirtest PROPERTIES ENABLE_EXPORTS ON)
endif()

ecm_add_tests(
  deletejobtest.cpp
  deleteortrashjobtest.cpp
  LINK_LIBRARIES KF6::KIOCore KF6::I18n KF6::ConfigCore KF6::Service Qt6::Test Qt6::Network Qt6::Xml
)

target_link_libraries(deleteortrashjobtest KF6::KIOWidgets KF6::GuiAddons KF6::WidgetsAddons)
if(TARGET Qt6::DBus)
  target_link_libraries(deletejobtest Qt6::DBus)
endif()
if(WIN32)
  target_link_libraries(deleteortrashjobtest shell32)
endif()

# disable some tests that fail on Windows ATM
if (NOT WIN32)
  ecm_add_tests(
    jobtest.cpp
    copyjobtest.cpp
    kfileitemtest.cpp
    mkpathjobtest.cpp
    krecentdocumenttest.cpp
    LINK_LIBRARIES KF6::KIOCore KF6::I18n KF6::ConfigCore KF6::Service Qt6::Test Qt6::Network Qt6::Xml
  )

  target_link_libraries(kfileitemtest Qt6::Concurrent)
  if(TARGET faultfsmount)
    target_link_libraries(jobtest faultfsmount) # slowFolder()
  endif()
  if(ACL_FOUND)
    target_link_libraries(jobtest ${ACL_LIBS}) # copyFilePreservesAcl()
  endif()

  # this should be done by cmake, see bug 371721
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set_property(TARGET jobtest APPEND PROPERTY AUTOMOC_MOC_OPTIONS --include ${CMAKE_BINARY_DIR}/src/core/moc_predefs.h)
  endif()
endif()

if (HAVE_QTDBUS)
  ecm_add_test(
    fusemountjobtest.cpp
    LINK_LIBRARIES KF6::KIOCore Qt6::DBus Qt6::Test
  )
endif()

ecm_add_test(
    connectionbackendtest.cpp
    ../src/core/connectionbackend.cpp
    ../src/core/socketconnectionbackend.cpp
    ../src/core/kiocoreconnectiondebug.cpp
    TEST_NAME connectionbackendtest
    LINK_LIBRARIES KF6::KIOCore Qt6::Test Qt6::Network KF6::I18n
)

ecm_add_test(
    threadconnectionbackendtest.cpp
    ../src/core/threadconnectionbackend.cpp
    ../src/core/connectionbackend.cpp
    ../src/core/kiocoreconnectiondebug.cpp
    TEST_NAME threadconnectionbackendtest
    LINK_LIBRARIES KF6::KIOCore Qt6::Test Qt6::Network KF6::I18n
)

# as per sysadmin request these are limited to linux only! https://invent.kde.org/frameworks/kio/-/merge_requests/1008
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND USE_FTPD_WSGIDAV_UNITTEST)
    include(FindGem)
    find_gem(ftpd)
    set_package_properties(Gem_ftpd PROPERTIES TYPE REQUIRED
        DESCRIPTION "Ruby ftpd gem. Either install it from your distribution's repos or by running `gem install --user-install ftpd`, which will install it under your user's home dir."
        PURPOSE "Ruby gem 'ftpd' required for testing the ftp worker."
        URL "https://rubygems.org/gems/ftpd")
    add_definitions(-DRubyExe_EXECUTABLE="${RubyExe_EXECUTABLE}")
    ecm_add_tests(
        ftptest.cpp
        LINK_LIBRARIES KF6::KIOCore KF6::I18n Qt6::Test Qt6::Network
    )

    find_package(WsgidavExe)
    set_package_properties(WsgidavExe PROPERTIES TYPE REQUIRED
        DESCRIPTION "Python webdav server. Can be easily installed by running `pip3 install wsgidav`, which will install it under your user's home dir."
        PURPOSE "wsgidav required for running the webdavtest."
        URL "https://pypi.org/project/WsgiDAV/")
    ecm_add_tests(
        webdavtest.cpp
        LINK_LIBRARIES KF6::KIOCore Qt6::Test Qt6::Network
    )
endif()

if (TARGET KF6::KIOGui)
  set(ECM_TEST_NAME_PREFIX "kiogui-")

  ecm_add_tests(
    favicontest.cpp
    openurljobtest.cpp
    kemailclientlauncherjobtest.cpp
    filepreviewjobtest.cpp
    LINK_LIBRARIES KF6::KIOCore KF6::KIOGui KF6::WindowSystem Qt6::Test
  )

  target_link_libraries(favicontest Qt6::Concurrent)

  # The thumbnail cache functions and the standard thumbnail job are internal to KIOGui and not
  # exported, so the test builds them rather than looking for them in the library.
  target_sources(filepreviewjobtest PRIVATE
    ${CMAKE_SOURCE_DIR}/src/gui/thumbnailcache_p.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/standardthumbnailjob.cpp
    ${CMAKE_SOURCE_DIR}/src/gui/standardthumbnailjob_p.h
  )

  # disable some tests that fail on Windows ATM
  if (NOT WIN32)
    foreach(_kprocessrunnerTest applicationlauncherjob commandlauncherjob kterminallauncherjob)
      foreach(_systemd "" "SCOPE" "SERVICE")
        set(_scope 0)
        set(_service 0)
        set(_forking 0)
        if(_systemd STREQUAL "SERVICE")
          set(KPR_TEST_TARGET ${_kprocessrunnerTest}_servicetest)
          set(_service 1)
        elseif(_systemd STREQUAL "SCOPE")
          set(KPR_TEST_TARGET ${_kprocessrunnerTest}_scopetest)
          set(_scope 1)
        else()
          set(KPR_TEST_TARGET ${_kprocessrunnerTest}_forkingtest)
          set(_forking 1)
        endif()
        add_executable(${KPR_TEST_TARGET} ${_kprocessrunnerTest}test.cpp)
        target_link_libraries(${KPR_TEST_TARGET} KF6::WindowSystem KF6::KIOCore KF6::KIOGui Qt6::Test)
        ecm_mark_as_test(${KPR_TEST_TARGET})
        set(KPR_TEST_NAME "${ECM_TEST_NAME_PREFIX}${KPR_TEST_TARGET}")
        add_test(NAME ${KPR_TEST_NAME} COMMAND ${KPR_TEST_TARGET})
        set_tests_properties(${KPR_TEST_NAME} PROPERTIES ENVIRONMENT
          "_KDE_APPLICATIONS_AS_SERVICE=${_service};
          _KDE_APPLICATIONS_AS_SCOPE=${_scope};
          _KDE_APPLICATIONS_AS_FORKING=${_forking};"
          )
      endforeach()
    endforeach()
  endif()
endif()

if (NOT ANDROID)
if (TARGET KF6::KIOWidgets)
set(ECM_TEST_NAME_PREFIX "kiowidgets-")

ecm_add_tests(
 clipboardupdatertest.cpp
 kfileitemactionstest.cpp
 pastetest.cpp
 renamefiledialogtest.cpp
 kurifiltersearchprovideractionstest.cpp
 kurlcompletiontest.cpp
 openwithtest.cpp
 ENVIRONMENT QT_QPA_PLATFORM=offscreen
 LINK_LIBRARIES KF6::KIOCore KF6::KIOWidgets Qt6::Test ${DBUS_LIB}
)
target_link_libraries(openwithtest KF6::Service KF6::ConfigCore)

foreach(application IN ITEMS QCoreApplication QGuiApplication QApplication)
  ecm_add_test(jobuidelegatefactorytest.cpp
    TEST_NAME jobuidelegatefactorytest_${application}
    ENVIRONMENT QT_QPA_PLATFORM=offscreen
    LINK_LIBRARIES KF6::KIOCore KF6::KIOWidgets Qt6::Test
  )
  target_compile_definitions(jobuidelegatefactorytest_${application} PRIVATE TEST_APPLICATION=${application})
endforeach()

# disable some tests that fail on Windows ATM
if (NOT WIN32)
  ecm_add_tests(
    desktopexecparsertest.cpp # desktopexecparsertest needs a classic unix shell & terminal
    dropjobtest.cpp
    fileundomanagertest.cpp
    kdirmodeltest.cpp
    kdynamicjobtrackernowidgetstest.cpp
    ENVIRONMENT QT_QPA_PLATFORM=offscreen
    LINK_LIBRARIES KF6::KIOCore KF6::KIOWidgets Qt6::Test ${DBUS_LIB}
  )
  set(_libexec_dir_kf "${KDE_INSTALL_FULL_LIBEXECDIR_KF}")
  target_compile_definitions(desktopexecparsertest PRIVATE "KDE_INSTALL_FULL_LIBEXECDIR_KF=\"${_libexec_dir_kf}\"")
endif()

# disable some tests that fail on Windows ATM
if (NOT WIN32)
  set(kurifiltertest_libs KF6::KIOCore KF6::KIOWidgets Qt6::Test ${DBUS_LIB})

  set(URIFILTER_COLON_TEST kurifiltertest-colon-separator)
  ecm_add_test(kurifiltertest.cpp
      LINK_LIBRARIES ${kurifiltertest_libs}
      ENVIRONMENT QT_QPA_PLATFORM=offscreen
      TEST_NAME ${URIFILTER_COLON_TEST}
  )
  target_compile_definitions(${URIFILTER_COLON_TEST} PUBLIC "-DWEBSHORTCUT_SEPARATOR=':'")

  set(URIFILTER_SPACE_TEST kurifiltertest-space-separator)
  ecm_add_test(kurifiltertest.cpp
      LINK_LIBRARIES ${kurifiltertest_libs}
      ENVIRONMENT QT_QPA_PLATFORM=offscreen
      TEST_NAME ${URIFILTER_SPACE_TEST}
  )
  target_compile_definitions(${URIFILTER_SPACE_TEST} PUBLIC "-DWEBSHORTCUT_SEPARATOR=' '")

  set_tests_properties(kiowidgets-kurifiltertest-space-separator PROPERTIES RUN_SERIAL TRUE)

  # Same as kurlcompletiontest, but with immediate return, and results posted by thread later
  ecm_add_test(
    kurlcompletiontest.cpp
    TEST_NAME kurlcompletiontest-nowait
    ENVIRONMENT QT_QPA_PLATFORM=offscreen
    LINK_LIBRARIES KF6::KIOCore KF6::KIOWidgets Qt6::Test
  )
  set_target_properties(kurlcompletiontest-nowait PROPERTIES COMPILE_FLAGS "-DNO_WAIT")
endif()

endif()

if (TARGET KF6::KIOFileWidgets)
set(ECM_TEST_NAME_PREFIX "kiofilewidgets-")

include_directories(${CMAKE_SOURCE_DIR}/src/filewidgets ${CMAKE_BINARY_DIR}/src/filewidgets)
ecm_add_tests(
 kurlnavigatortest.cpp
 kurlcomboboxtest.cpp
 kdiroperatortest.cpp
 kfilecustomdialogtest.cpp
 kurlrequestertest.cpp
 kfilefiltercombotest.cpp
 ENVIRONMENT QT_QPA_PLATFORM=offscreen
 LINK_LIBRARIES KF6::KIOFileWidgets KF6::KIOWidgets KF6::Bookmarks Qt6::Test KF6::I18n KF6::WindowSystem
)

# disable some tests that fail on Windows ATM
if (NOT WIN32)
  ecm_add_tests(
    kfilecopytomenutest.cpp
    kfilewidgettest.cpp
    knewfilemenutest.cpp
    kfileplacesmodeltest.cpp
    kfileplacesviewtest.cpp
    kdirlistertest.cpp
    ENVIRONMENT QT_QPA_PLATFORM=offscreen
    LINK_LIBRARIES KF6::KIOFileWidgets KF6::KIOWidgets KF6::Bookmarks Qt6::Test KF6::I18n KF6::WindowSystem
  )

  set_tests_properties(kiofilewidgets-kfileplacesmodeltest PROPERTIES RUN_SERIAL TRUE)
  set_tests_properties(kiofilewidgets-kfileplacesviewtest PROPERTIES RUN_SERIAL TRUE)
  # About 25 file widgets, each saving its settings and starting a worker: about 10 s on a fast
  # machine, longer than the default per-test timeout of the CI on a slow one.
  set_tests_properties(kiofilewidgets-kfilewidgettest PROPERTIES TIMEOUT 180)

  ecm_add_test(
    dropintonewfolderplugintest.cpp
    TEST_NAME dropintonewfolderplugintest
    NAME_PREFIX "kiofilewidgets-"
    LINK_LIBRARIES KF6::KIOFileWidgets KF6::KIOWidgets KF6::KIOGui KF6::I18n KF6::CoreAddons Qt6::Test Qt6::Widgets
  )
  # Load the real built plugin by path, and make sure it is built first.
  target_compile_definitions(dropintonewfolderplugintest PRIVATE DROPINTONEWFOLDER_PLUGIN_PATH="$<TARGET_FILE:dropintonewfolder>")
  add_dependencies(dropintonewfolderplugintest dropintonewfolder)
  set_tests_properties(kiofilewidgets-dropintonewfolderplugintest PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# TODO: fix symbol exports for windows -> 'KSambaShare::KSambaShare': inconsistent dll linkage
if (NOT WIN32)
ecm_add_test(
    ksambashareprivatetest.cpp
    ../src/core/ksambashare.cpp
    ../src/core/kiocoredebug.cpp
    TEST_NAME ksambashareprivatetest
    NAME_PREFIX "kiocore-"
    LINK_LIBRARIES KF6::KIOCore Qt6::Test Qt6::Network
)

# A test of its own, as it replaces testparm and net in PATH before KSambaShare loads.
ecm_add_test(
    ksambashareloadtest.cpp
    TEST_NAME ksambashareloadtest
    NAME_PREFIX "kiocore-"
    LINK_LIBRARIES KF6::KIOCore Qt6::Test
)
endif()

endif()
endif()

# Benchmark, compiled, but not run automatically with ctest
add_executable(kcoredirlister_benchmark kcoredirlister_benchmark.cpp)
target_link_libraries(kcoredirlister_benchmark KF6::KIOCore KF6::KIOWidgets Qt6::Test)

add_executable(udsentry_api_comparison_benchmark udsentry_api_comparison_benchmark.cpp)
target_link_libraries(udsentry_api_comparison_benchmark KF6::KIOCore KF6::KIOWidgets Qt6::Test)

add_executable(udsentry_benchmark udsentry_benchmark.cpp)
target_link_libraries(udsentry_benchmark KF6::KIOCore KF6::KIOWidgets Qt6::Test)

add_executable(ksambashare_benchmark ksambashare_benchmark.cpp)
target_link_libraries(ksambashare_benchmark KF6::KIOCore Qt6::Test)

add_executable(kchecksums_benchmark kchecksums_benchmark.cpp)
target_link_libraries(kchecksums_benchmark KF6::KIOCore KF6::KIOWidgets Qt6::Test Qt6::Concurrent)
target_include_directories(kchecksums_benchmark PRIVATE ${CMAKE_SOURCE_DIR}/src/widgets ${CMAKE_BINARY_DIR}/src/widgets)
