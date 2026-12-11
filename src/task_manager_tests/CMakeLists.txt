# Test carriers for the Exec runtime (see agent/README.md §7.2).
#
# Built only when UTILPP_BUILD_TESTS is ON, because these executables are the sole
# reason utilpp touches sentry-native: a crash here has to leave a minidump behind,
# otherwise "it exited 0" is the only evidence and that is not enough.
#
#   cmake --build <build> --target exec_smoke exec_sched --config Debug
#   <build>/bin/Debug/exec_smoke.exe                 -> SMOKE_OK, exit 0
#   <build>/bin/Debug/exec_sched.exe                 -> SCHED_OK, exit 0
#   powershell -NoProfile -File RunGuarded.ps1       -> N runs, no crash dialog

# crashpad runs out of process, so the handler executable has to be reachable by
# absolute path. It ships in the same prefix as the package config, which the
# imported target already points at through its include directory.
get_target_property(SENTRY_INC sentry::sentry INTERFACE_INCLUDE_DIRECTORIES)
get_filename_component(SENTRY_PREFIX "${SENTRY_INC}" DIRECTORY)
set(SENTRY_HANDLER "${SENTRY_PREFIX}/bin/crashpad_handler.exe")
message(STATUS "task_manager_tests crashpad handler: ${SENTRY_HANDLER}")

# The carriers link the shared builds by default, i.e. exactly what a real consumer
# gets: task_manager.dll plus a module of its own, two CRTs in one process. That is the
# configuration in which the pool's checked-iterator chain would be written from two
# modules, and it is the configuration the runtime must be correct in - the pool is
# reached only through Runtime::Post / Runtime::Switch, so this module never
# instantiates exec::static_thread_pool (agent/README.md §7.2.3).
#
# Set this ON to link the *_a variants instead: one CRT, one heap, one lock. Useful to
# tell a genuine lifetime bug apart from a cross-module one.
option(UTILPP_TEST_STATIC_LIBS "link the *_a utilpp variants into the test carriers" OFF)

if(UTILPP_TEST_STATIC_LIBS)
    set(UTILPP_TEST_LIBS UTILPP::task_manager_a UTILPP::simple_utilpp_a UTILPP::simple_logger_a)
else()
    set(UTILPP_TEST_LIBS UTILPP::task_manager UTILPP::simple_utilpp UTILPP::simple_logger)
endif()

# Exercises the whole runtime: frames, timers, work dispatch, teardown ordering.
add_executable(exec_smoke main.cpp SentryCrash.h)
target_link_libraries(exec_smoke PRIVATE
    ${UTILPP_TEST_LIBS}
    sentry::sentry)

# Header-only stress test for MainScheduler: no utilpp library is linked at all, so
# what it proves is that the scheduler is usable purely through its public headers.
add_executable(exec_sched sched_stress.cpp)
target_include_directories(exec_sched PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../task_manager/public")
target_link_libraries(exec_sched PRIVATE
	UTILPP::simple_util_header
	STDEXEC::stdexec
	concurrentqueue::concurrentqueue
	sentry::sentry)

foreach(TEST_TARGET IN ITEMS exec_smoke exec_sched)
	# stdexec requires the conforming __cplusplus value.
	if(MSVC)
		target_compile_options(${TEST_TARGET} PRIVATE /Zc:__cplusplus /Zc:preprocessor)
	endif()

	# The imported sentry is the static-CRT variant; a harness built with the DLL
	# runtime stops the link with LNK2038, so it follows the same switch.
	if(UTILPP_STATIC_CRT AND MSVC)
		set_target_properties(${TEST_TARGET} PROPERTIES
			MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()

	set_target_properties(${TEST_TARGET} PROPERTIES FOLDER "utilpp/tests")
	target_compile_definitions(${TEST_TARGET} PRIVATE
		SENTRY_HANDLER_PATH="${SENTRY_HANDLER}"
		SENTRY_DB_PATH="${CMAKE_CURRENT_BINARY_DIR}/sentry-db/${TEST_TARGET}")
endforeach()
