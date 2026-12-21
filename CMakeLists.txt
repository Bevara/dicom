cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(DICOM_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dmx_dcm.c
        ${CMAKE_CURRENT_SOURCE_DIR}/dcm_parse.c
        ${CMAKE_CURRENT_SOURCE_DIR}/dcm_json.c
)

# No third-party archive: the DICOM file layout is read in dcm_parse.c,
# written from DICOM PS3.5. Compressed frames go to the existing decoders;
# zlib (emscripten's port) inflates the deflated transfer syntax.
SET(DICOM_LIBS)

SET(DICOM_INC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(dicom
        "${DICOM_SRC}"
        "${DICOM_LIBS}"
        []
        ""
        "${DICOM_INC}"
        "-s USE_ZLIB=1 -lz"
        "1")
