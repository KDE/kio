# SPDX-FileCopyrightText: 2026 Méven Car <meven@kde.org>
# SPDX-License-Identifier: BSD-3-Clause

# Precompiled headers shared between targets.
#
# Every source of KIO parses the same Qt headers again, and they take most of the build time. A
# precompiled header holds them parsed once, but one for each target costs more than it saves, as
# most targets are small. So the targets share them: those that compile with the same flags form
# a family, and each family reuses the precompiled header of one host target.
#
# A precompiled header is only correct where the macros that its headers test have the values of
# its build. GCC checks this and falls back to parsing the headers, clang does not check it. So a
# family is the set of targets with the same QT_ macros and the same position-independent code,
# and its host is an object library that defines exactly these macros.

set(KIO_PRECOMPILED_HEADERS
    <QByteArray>
    <QDebug>
    <QFile>
    <QHash>
    <QList>
    <QLoggingCategory>
    <QMap>
    <QMetaType>
    <QObject>
    <QPointer>
    <QSharedDataPointer>
    <QString>
    <QStringList>
    <QTimer>
    <QUrl>
    <QVariant>
)

# The targets of a directory and of all the directories below it.
function(_kio_collect_targets directory result)
    get_property(targets DIRECTORY ${directory} PROPERTY BUILDSYSTEM_TARGETS)
    get_property(subdirectories DIRECTORY ${directory} PROPERTY SUBDIRECTORIES)
    foreach(subdirectory ${subdirectories})
        _kio_collect_targets(${subdirectory} subdirectory_targets)
        list(APPEND targets ${subdirectory_targets})
    endforeach()
    set(${result} ${targets} PARENT_SCOPE)
endfunction()

# The QT_ macros of a target, which are the ones that the Qt headers test. Those that only name a
# linked module or the test folders are left out, as the headers do not test them.
function(_kio_qt_macros target result)
    get_target_property(directory ${target} SOURCE_DIR)
    get_property(directory_definitions DIRECTORY ${directory} PROPERTY COMPILE_DEFINITIONS)
    get_target_property(target_definitions ${target} COMPILE_DEFINITIONS)
    set(macros)
    foreach(definition ${directory_definitions} ${target_definitions})
        if(definition MATCHES "^QT_" AND NOT definition MATCHES "^QT_[A-Z_]*_LIB$" AND NOT definition MATCHES "^QT_TESTCASE_")
            list(APPEND macros ${definition})
        endif()
    endforeach()
    list(REMOVE_DUPLICATES macros)
    list(SORT macros)
    set(${result} ${macros} PARENT_SCOPE)
endfunction()

# Give each target that compiles C++ the precompiled headers of its family. With ENABLE_PCH off,
# only the tests get them.
function(kio_share_precompiled_headers)
    if(CMAKE_DISABLE_PRECOMPILE_HEADERS)
        return()
    endif()

    _kio_collect_targets(${CMAKE_SOURCE_DIR} targets)
    get_property(top_definitions DIRECTORY ${CMAKE_SOURCE_DIR} PROPERTY COMPILE_DEFINITIONS)
    set(top_macros)
    foreach(definition ${top_definitions})
        if(definition MATCHES "^QT_")
            list(APPEND top_macros ${definition})
        endif()
    endforeach()

    set(families)
    foreach(target ${targets})
        get_target_property(type ${target} TYPE)
        if(NOT type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY|EXECUTABLE)$")
            continue()
        endif()
        get_target_property(sources ${target} SOURCES)
        if(NOT sources MATCHES "\\.cpp" OR sources MATCHES "\\.c(;|$)")
            continue()
        endif()

        get_target_property(directory ${target} SOURCE_DIR)
        file(RELATIVE_PATH directory ${CMAKE_SOURCE_DIR} ${directory})
        if(NOT ENABLE_PCH AND NOT directory MATCHES "(^|/)(autotests|tests)(/|$)")
            continue()
        endif()

        get_target_property(position_independent ${target} POSITION_INDEPENDENT_CODE)
        if(type MATCHES "^(SHARED_LIBRARY|MODULE_LIBRARY)$" OR position_independent)
            set(position_independent ON)
        else()
            set(position_independent OFF)
        endif()
        _kio_qt_macros(${target} macros)
        string(SHA1 family "${position_independent};${macros}")
        string(SUBSTRING ${family} 0 8 family)
        set(host kio_precompiled_headers_${family})

        if(NOT TARGET ${host})
            add_library(${host} OBJECT ${CMAKE_BINARY_DIR}/kio_precompiled_headers.cpp)
            set_target_properties(${host} PROPERTIES POSITION_INDEPENDENT_CODE ${position_independent})
            target_link_libraries(${host} PRIVATE Qt6::Core)
            # The host is in the top folder, so it starts from the macros of that folder.
            foreach(macro ${top_macros})
                if(NOT macro IN_LIST macros)
                    string(REGEX REPLACE "=.*" "" name ${macro})
                    target_compile_options(${host} PRIVATE -U${name})
                endif()
            endforeach()
            foreach(macro ${macros})
                if(NOT macro IN_LIST top_macros)
                    target_compile_definitions(${host} PRIVATE ${macro})
                endif()
            endforeach()
            target_precompile_headers(${host} PRIVATE ${KIO_PRECOMPILED_HEADERS})
            list(APPEND families ${host})
        endif()
        target_precompile_headers(${target} REUSE_FROM ${host})
    endforeach()

    list(LENGTH families count)
    message(STATUS "Precompiled headers: ${count} families")
endfunction()

file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/kio_precompiled_headers.cpp CONTENT "")
