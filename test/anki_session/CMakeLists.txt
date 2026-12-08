add_executable(AnkiSessionTest AnkiSessionTest.cpp)
target_link_libraries(AnkiSessionTest PRIVATE crosspoint_test_common GTest::gtest_main)
target_include_directories(AnkiSessionTest PRIVATE ${REPO_ROOT}/src)
gtest_discover_tests(AnkiSessionTest)

add_executable(AnkiQueueTest AnkiQueueTest.cpp ${REPO_ROOT}/src/anki/AnkiQueue.cpp)
target_include_directories(AnkiQueueTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/stubs ${REPO_ROOT}/src)
target_link_libraries(AnkiQueueTest PRIVATE crosspoint_test_common GTest::gtest_main ArduinoJson)
gtest_discover_tests(AnkiQueueTest)
