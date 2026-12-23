# Fills the names, links and default theme of one brand build into the C++ header and the
# packaging. CMakeLists.txt includes it; it also runs alone, to check the packaging unbuilt:
#
#   cmake -DKY_BRAND=ky -DKYAUTH_BRAND_OUT=/tmp/ky -P cmake/brand.cmake
#
# packaging/brand/<brand>/brand-build.json is ky-ui's generated build input, committed as is:
# `KY_BRAND=<brand> node <ky-ui>/scripts/brand.mjs`.
#
# packaging/app-id.json is the one place for each app's ID. Everything the two apps must not share
# comes from it here: click name, D-Bus name, data and config folders, files and executable. KyAuth's
# are the ones people already have installed; changing one strands their data and updates.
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
file(READ "${KYAUTH_ROOT}/packaging/app-id.json" ids)
string(JSON KY_APP_ID GET "${ids}" ${KY_BRAND})
string(JSON ky_id GET "${ids}" ky)
if(NOT KY_APP_ID MATCHES "^[a-z][a-z0-9]*\\.([a-z][a-z0-9]*)\\.([a-z][a-z0-9]*)$")
    message(FATAL_ERROR "\"${KY_APP_ID}\" is not a three-part lower-case app ID")
endif()
set(KY_CLICK_NAME "${CMAKE_MATCH_2}.${CMAKE_MATCH_1}") # app.busnes.kyauth is the click kyauth.busnes
if(KY_BRAND STREQUAL "ky")
    set(KY_EXECUTABLE kyauth)
    set(KY_DATA_DIR kyauth) # under ~/.local/share and ~/.config; a click uses its own name
else()
    if(KY_APP_ID STREQUAL ky_id)
        message(FATAL_ERROR "Krotri Auth cannot use KyAuth's ID: it would replace KyAuth on people's phones")
    endif()
    set(KY_EXECUTABLE krotri-auth)
    set(KY_DATA_DIR "${KY_APP_ID}")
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

foreach(file src/core/brand.h packaging/nura/app.desktop packaging/nura/app.metainfo.xml
             packaging/click/kyauth.desktop packaging/click/push-helper.json)
    get_filename_component(name "${file}" NAME)
    string(REGEX REPLACE "^app\\." "${KY_APP_ID}." name "${name}")
    configure_file("${KYAUTH_ROOT}/${file}.in" "${KYAUTH_BRAND_OUT}/${name}" @ONLY)
endforeach()

# KyAuth's Flatpak manifest is the committed one. Krotri Auth's is that file with its own ID.
if(KY_BRAND STREQUAL "krotri")
    file(READ "${KYAUTH_ROOT}/packaging/flatpak/${ky_id}.yaml" manifest)
    foreach(edit "app-id: ${ky_id}\n|app-id: ${KY_APP_ID}\n" "command: kyauth\n|command: ${KY_EXECUTABLE}\n"
                 "-DKY_BRAND=ky\n|-DKY_BRAND=krotri\n" "path: ../..\n|path: ${KYAUTH_ROOT}\n")
        string(REPLACE "|" ";" edit "${edit}")
        list(GET edit 0 from)
        list(GET edit 1 to)
        string(FIND "${manifest}" "${from}" at)
        if(at EQUAL -1)
            message(FATAL_ERROR "packaging/flatpak/${ky_id}.yaml has no \"${from}\" to replace")
        endif()
        string(REPLACE "${from}" "${to}" manifest "${manifest}")
    endforeach()
    file(WRITE "${KYAUTH_BRAND_OUT}/${KY_APP_ID}.yaml" "${manifest}")
endif()
