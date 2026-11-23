# Test creating and transwrapping separate field encoded AVC

include("${TEST_SOURCE_DIR}/../testing.cmake")


if(TEST_MODE STREQUAL "check")
    set(output_file_1 test_1.mxf)
elseif(TEST_MODE STREQUAL "samples")
    file(MAKE_DIRECTORY ${BMX_TEST_SAMPLES_DIR})

    set(output_file_1 ${BMX_TEST_SAMPLES_DIR}/test_avc_separate_fields_1.mxf)
else()
    set(output_file_1 test_1.mxf)
endif()

set(create_command ${RAW2BMX}
    --regtest-real
    -t op1a
    -o ${output_file_1}
    --clip test
    --avc "${TEST_SOURCE_DIR}/separate_fields_gop.h264"
)

run_test_a(
    "${TEST_MODE}"
    "${BMX_TEST_WITH_VALGRIND}"
    ""
    ""
    ""
    "${create_command}"
    ""
    ""
    ""
    "${output_file_1}"
    "test_avc_separate_fields_1.md5"
    ""
    ""
)


if(TEST_MODE STREQUAL "check")
    set(output_file_2 test.mxf)
elseif(TEST_MODE STREQUAL "samples")
    set(output_file_2 ${BMX_TEST_SAMPLES_DIR}/test_avc_separate_fields_2.mxf)
else()
    set(output_file_2 test.mxf)
endif()

set(create_command ${BMXTRANSWRAP}
    --regtest
    -t op1a
    -o ${output_file_2}
    --clip test
    ${output_file_1}
)

run_test_a(
    "${TEST_MODE}"
    "${BMX_TEST_WITH_VALGRIND}"
    ""
    ""
    ""
    "${create_command}"
    ""
    ""
    ""
    "${output_file_2}"
    "test_avc_separate_fields_2.md5"
    ""
    ""
)


# MPS-1817: a bottom field first stream coded as field pictures (PAFF) - each frame's first field the bottom one, 25
# frames of 1080i25 coded by MainConcept. The parser forgot the stream's first-field parity at every frame and refused
# frame 1 ("AVC field order changed to bottom field first").

if(TEST_MODE STREQUAL "check")
    set(output_file_3 test_bff_1.mxf)
elseif(TEST_MODE STREQUAL "samples")
    set(output_file_3 ${BMX_TEST_SAMPLES_DIR}/test_avc_separate_fields_3.mxf)
else()
    set(output_file_3 test_bff_1.mxf)
endif()

set(create_command ${RAW2BMX}
    --regtest-real
    -t op1a
    -o ${output_file_3}
    --clip test
    --avc "${TEST_SOURCE_DIR}/separate_fields_bff.h264"
)

run_test_a(
    "${TEST_MODE}"
    "${BMX_TEST_WITH_VALGRIND}"
    ""
    ""
    ""
    "${create_command}"
    ""
    ""
    ""
    "${output_file_3}"
    "test_avc_separate_fields_3.md5"
    ""
    ""
)


if(TEST_MODE STREQUAL "check")
    set(output_file_4 test_bff.mxf)
elseif(TEST_MODE STREQUAL "samples")
    set(output_file_4 ${BMX_TEST_SAMPLES_DIR}/test_avc_separate_fields_4.mxf)
else()
    set(output_file_4 test_bff.mxf)
endif()

set(create_command ${BMXTRANSWRAP}
    --regtest
    -t op1a
    -o ${output_file_4}
    --clip test
    ${output_file_3}
)

run_test_a(
    "${TEST_MODE}"
    "${BMX_TEST_WITH_VALGRIND}"
    ""
    ""
    ""
    "${create_command}"
    ""
    ""
    ""
    "${output_file_4}"
    "test_avc_separate_fields_4.md5"
    ""
    ""
)


# MPS-1817: a top field first field coded stream whose frames are small enough for the raw reader to hold the rest of
# the stream at once (8 KiB blocks). The parser left a field pair's second field for a next call, which the reader
# never made at the end of its data: it took everything from the first field on as one frame.

if(TEST_MODE STREQUAL "check")
    set(output_file_5 test_tff_small.mxf)
elseif(TEST_MODE STREQUAL "samples")
    set(output_file_5 ${BMX_TEST_SAMPLES_DIR}/test_avc_separate_fields_5.mxf)
else()
    set(output_file_5 test_tff_small.mxf)
endif()

set(create_command ${RAW2BMX}
    --regtest-real
    -t op1a
    -o ${output_file_5}
    --clip test
    --avc "${TEST_SOURCE_DIR}/separate_fields_tff_small.h264"
)

run_test_a(
    "${TEST_MODE}"
    "${BMX_TEST_WITH_VALGRIND}"
    ""
    ""
    ""
    "${create_command}"
    ""
    ""
    ""
    "${output_file_5}"
    "test_avc_separate_fields_5.md5"
    ""
    ""
)
