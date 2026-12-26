add_executable(test_damaged_files test_damaged_files.cpp)
target_link_libraries(test_damaged_files bmx MXFpp MXF)
target_include_directories(test_damaged_files PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/deps/libMXFpp
    ${PROJECT_SOURCE_DIR}/deps/libMXF
)

add_test(NAME damaged_files_unit_tests COMMAND test_damaged_files)
# a walk that doesn't end fails the test
set_tests_properties(damaged_files_unit_tests PROPERTIES TIMEOUT 300)
