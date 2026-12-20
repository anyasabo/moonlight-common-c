# Unit tests. Each test compiles the module under test with stubs for its
# callers, so it does not need a network connection or a host.
#
# The tests take the compile options, the definitions and the include
# directories of the library target, so they compile the library sources the
# same way as the library does.

add_executable(RtpVideoQueueTest
  RtpVideoQueueTest.c
  ${PROJECT_SOURCE_DIR}/src/RtpVideoQueue.c
  ${PROJECT_SOURCE_DIR}/nanors/rs.c
  ${PROJECT_SOURCE_DIR}/nanors/deps/obl/oblas_common.c
  ${PROJECT_SOURCE_DIR}/nanors/deps/obl/oblas_lite.c
)

target_compile_options(RtpVideoQueueTest PRIVATE $<TARGET_PROPERTY:moonlight-common-c,COMPILE_OPTIONS>)
target_compile_definitions(RtpVideoQueueTest PRIVATE $<TARGET_PROPERTY:moonlight-common-c,COMPILE_DEFINITIONS>)
target_include_directories(RtpVideoQueueTest PRIVATE
  $<TARGET_PROPERTY:moonlight-common-c,INCLUDE_DIRECTORIES>
  ${PROJECT_SOURCE_DIR}/enet/include
)

add_test(NAME RtpVideoQueueTest COMMAND RtpVideoQueueTest)
