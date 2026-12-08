enable_testing()

# Justified layout test
add_executable(justified_layout_test justified_layout_test.cpp)
target_include_directories(justified_layout_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(justified_layout_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME justified_layout_test COMMAND justified_layout_test)

# Treemap layout test
add_executable(treemap_layout_test treemap_layout_test.cpp)
target_include_directories(treemap_layout_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_options(treemap_layout_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME treemap_layout_test COMMAND treemap_layout_test)

# Database test
add_executable(database_test database_test.cpp)
target_link_libraries(database_test PRIVATE picexplore_core)
target_compile_options(database_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME database_test COMMAND database_test)

# SIFT similarity test and benchmark
add_executable(sift_test sift_test.cpp)
target_link_libraries(sift_test PRIVATE picexplore_core)
target_compile_options(sift_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME sift_test COMMAND sift_test)

# Settings test
add_executable(settings_test settings_test.cpp)
target_link_libraries(settings_test PRIVATE picexplore_core)
target_compile_options(settings_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME settings_test COMMAND settings_test)

# PDF Generation and Export test
add_executable(pdf_test pdf_test.cpp)
target_link_libraries(pdf_test PRIVATE picexplore_services)
target_compile_options(pdf_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
add_test(NAME pdf_test COMMAND pdf_test)

function(add_service_test name)
    add_executable(${name} ${name}.cpp ${ARGN})
    target_link_libraries(${name} PRIVATE picexplore_services)
    target_compile_options(${name} PRIVATE ${PICEXPLORE_TEST_FLAGS})
    add_test(NAME ${name} COMMAND ${name})
endfunction()

add_service_test(catalog_test)
add_service_test(reconcile_test)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_service_test(watcher_test)
endif()
add_service_test(decoder_test)
add_service_test(djvu_reader_test)
add_service_test(pdf_reader_test)
add_service_test(archive_reader_test)
add_service_test(tile_test)
add_service_test(work_budget_test)

find_program(XVFB_RUN xvfb-run)
if(XVFB_RUN)
    add_executable(gui_session_test gui_session_test.cpp)
    target_link_libraries(gui_session_test PRIVATE picexplore_ui)
    target_compile_options(gui_session_test PRIVATE ${PICEXPLORE_TEST_FLAGS})
    add_test(NAME gui_session_test COMMAND ${XVFB_RUN} -a $<TARGET_FILE:gui_session_test>)
    set_tests_properties(gui_session_test PROPERTIES TIMEOUT 30)
endif()

# Local Variables:
# tab-width: 8
# mode: cmake
# indent-tabs-mode: t
# End:
# ex: shiftwidth=2 tabstop=8
