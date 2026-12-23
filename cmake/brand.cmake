# Fills the names, links and default theme of one brand build into the C++ header and the
# packaging. CMakeLists.txt includes it; it also runs alone, to check the packaging unbuilt:
#
#   cmake -DKY_BRAND=ky -DKYAUTH_BRAND_OUT=/tmp/ky -P cmake/brand.cmake
#
# packaging/brand/<brand>/brand-build.json is ky-ui's generated build input, committed as is:
# `KY_BRAND=<brand> node <ky-ui>/scripts/brand.mjs`. App IDs, the click name, D-Bus names, the
# binary and the data directory are not names and never change with the brand.
cmake_minimum_required(VERSION 3.19) # string(JSON)

get_filename_component(KYAUTH_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT KY_BRAND MATCHES "^(krotri|ky)$")
    message(FATAL_ERROR "KY_BRAND must be krotri or ky, not \"${KY_BRAND}\"")
endif()
set(KYAUTH_BRAND_DIR "${KYAUTH_ROOT}/packaging/brand/${KY_BRAND}")
file(READ "${KYAUTH_BRAND_DIR}/brand-build.json" json)

string(JSON KY_BRAND_NAME GET "${json}" products kyauth native name)
string(JSON KY_BRAND_LABEL GET "${json}" products kyauth native launcherLabel) # under the phone icon
string(JSON KY_IDENTITY_NAME GET "${json}" products kyidentity native name)
string(JSON KY_OPERATOR_LINE GET "${json}" strings operatorLine)
string(JSON KY_DEFAULT_PAIR GET "${json}" defaultTheme)
# Only the Krotri build has legal pages to link.
foreach(page eula privacy)
    string(TOUPPER "KY_${page}_URL" var)
    string(JSON ${var} ERROR_VARIABLE missing GET "${json}" legal ${page})
    if(missing)
        set(${var} "")
    endif()
endforeach()

if(KY_BRAND STREQUAL "krotri")
    set(KY_BRAND_KROTRI 1)
    set(KY_COLOR_LIGHT "#f3f4f7") # Heather Light's page
    set(KY_COLOR_DARK "#5b4482")  # the icon's ground
else()
    set(KY_BRAND_KROTRI 0)
    set(KY_COLOR_LIGHT "#f8f6f0")
    set(KY_COLOR_DARK "#bf3f18")
endif()
if(KY_DEFAULT_PAIR STREQUAL "system") # ky-ui's name for Busnes following the system
    set(KY_DEFAULT_PAIR "busnes-pair")
endif()

string(REPLACE " " "" plain_line "${KY_OPERATOR_LINE}") # it keeps "Ky Technologies" on one line
foreach(value KY_BRAND_NAME KY_BRAND_LABEL KY_IDENTITY_NAME plain_line KY_DEFAULT_PAIR)
    # Safe as they are in C++, JSON, XML and .desktop values.
    if(NOT "${${value}}" MATCHES "^[A-Za-z0-9 ,.-]+$")
        message(FATAL_ERROR "${value} \"${${value}}\" is empty or needs escaping this script does not do")
    endif()
endforeach()

foreach(file src/core/brand.h packaging/nura/app.busnes.kyauth.desktop
             packaging/nura/app.busnes.kyauth.metainfo.xml packaging/click/kyauth.desktop)
    get_filename_component(name "${file}" NAME)
    configure_file("${KYAUTH_ROOT}/${file}.in" "${KYAUTH_BRAND_OUT}/${name}" @ONLY)
endforeach()
