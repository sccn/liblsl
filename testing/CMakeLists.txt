project(lsltests
	VERSION 1.14.1
	LANGUAGES CXX
	DESCRIPTION "Unit tests for liblsl"
	)
enable_testing()
include(GNUInstallDirs)

option(LSL_BENCHMARKS "Enable benchmarks in unit tests" OFF)

# Default to system Catch2, but disable for macOS universal builds since
# Homebrew only installs for the host arch.
set(_lsl_prefer_system_catch2_default ON)
list(LENGTH CMAKE_OSX_ARCHITECTURES _lsl_n_osx_archs)
if(_lsl_n_osx_archs GREATER 1)
	set(_lsl_prefer_system_catch2_default OFF)
endif()
option(LSL_TESTS_PREFER_SYSTEM_CATCH2
	"Use system-installed Catch2 if found (auto-disabled for macOS universal builds)"
	${_lsl_prefer_system_catch2_default})
unset(_lsl_prefer_system_catch2_default)
unset(_lsl_n_osx_archs)

if(LSL_TESTS_PREFER_SYSTEM_CATCH2)
	find_package(Catch2 3 CONFIG QUIET)
endif()
if(NOT TARGET Catch2::Catch2)
	include(FetchContent)
	FetchContent_Declare(
			Catch2
			GIT_REPOSITORY https://github.com/catchorg/Catch2.git
			GIT_TAG        v3.4.0 # or a later release
	)
	FetchContent_MakeAvailable(Catch2)
endif()


add_library(catch_main OBJECT catch_main.cpp)
target_compile_features(catch_main PUBLIC cxx_std_14)
if(CMAKE_SYSTEM_NAME STREQUAL "Android")
	target_link_libraries(catch_main PUBLIC log)
endif()
find_package(Threads REQUIRED)
target_link_libraries(catch_main
	PUBLIC
		Threads::Threads
		Catch2::Catch2
)

target_compile_definitions(catch_main PRIVATE LSL_VERSION_INFO="${LSL_VERSION_INFO}")
if(LSL_BENCHMARKS)
	target_compile_definitions(catch_main PUBLIC CATCH_CONFIG_ENABLE_BENCHMARKING)
endif()

add_library(common OBJECT
	common/bytecmp.cpp
	common/bytecmp.hpp
	common/create_streampair.hpp
	common/comma_locale.hpp
	common/lsltypes.hpp
)
target_compile_features(common PUBLIC cxx_std_14)
target_include_directories(common PUBLIC
	$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../src>
)
target_link_libraries(common PUBLIC Catch2::Catch2)


add_executable(lsl_test_exported
	ext/DataType.cpp
	ext/string_chunk.cpp
	ext/discovery.cpp
	ext/inlet_open.cpp
	ext/inlet_reopen.cpp
	ext/move.cpp
	ext/outlet.cpp
	ext/streaminfo.cpp
	ext/sync_outlet.cpp
	ext/time.cpp
)
target_link_libraries(lsl_test_exported PRIVATE lsl common catch_main)


set(LSL_TEST_INTERNAL_SRCS
		int/clock_id.cpp
		int/drift_estimator.cpp
		int/inireader.cpp
		int/network.cpp
		int/same_clock_fallback.cpp
		int/stringfuncs.cpp
		int/streaminfo.cpp
		int/samples.cpp
		int/postproc.cpp
		int/serialization_v100.cpp
		int/sync_endian.cpp
		int/tcpserver.cpp
		int/time_stamping.cpp
		int/sendbuffer.cpp
)
if(NOT MINGW)
	LIST(APPEND LSL_INTERNAL_SRCS int/loguruthreadnames.cpp)
endif()
message(STATUS ${LSL_TEST_INTERNAL_SRCS})
add_executable(lsl_test_internal ${LSL_TEST_INTERNAL_SRCS})
target_link_libraries(lsl_test_internal PRIVATE lslobj lslboost common catch_main)

# runtime_config test needs a fresh api_config singleton, so it lives in its own executable.
add_executable(lsl_test_runtime_config int/runtime_config.cpp)
target_link_libraries(lsl_test_runtime_config PRIVATE lslobj lslboost common catch_main)

# time_config test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_time_config int/time_config.cpp)
target_link_libraries(lsl_test_time_config PRIVATE lslobj lslboost common catch_main)

# time_receiver test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_time_receiver int/time_receiver_drift.cpp)
target_link_libraries(lsl_test_time_receiver PRIVATE lslobj lslboost common catch_main)

# keepalive test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_keepalive int/keepalive.cpp)
target_link_libraries(lsl_test_keepalive PRIVATE lslobj lslboost common catch_main)

# resolve_bad_interface test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_resolve_bad_interface int/resolve_bad_interface.cpp)
target_link_libraries(lsl_test_resolve_bad_interface PRIVATE lslobj lslboost common catch_main)

# resolve_machine test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_resolve_machine int/resolve_machine.cpp)
target_link_libraries(lsl_test_resolve_machine PRIVATE lslobj lslboost common catch_main)

# resolve_over_tcp test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_resolve_over_tcp int/resolve_over_tcp.cpp)
target_link_libraries(lsl_test_resolve_over_tcp PRIVATE lslobj lslboost common catch_main)

# inlet_stall test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_inlet_stall int/inlet_stall.cpp)
target_link_libraries(lsl_test_inlet_stall PRIVATE lslobj lslboost common catch_main)

# resolve_query_port test sets the api_config singleton, so it lives in its own executable.
add_executable(lsl_test_resolve_query_port int/resolve_query_port.cpp)
target_link_libraries(lsl_test_resolve_query_port PRIVATE lslobj lslboost common catch_main)

if(LSL_BENCHMARKS)
	# to get somewhat reproducible performance numbers:
	# /usr/bin/time -v testing/lsl_test_exported --benchmark-samples 100  bounce
	# [unix only]     |   binary                |    nr. of samples      | test name
	target_sources(lsl_test_exported PRIVATE
		ext/bench_bounce.cpp
		ext/bench_common.cpp
		ext/bench_pushpull.cpp
	)
	target_sources(lsl_test_internal PRIVATE
		int/bench_sleep.cpp
		int/bench_timesync.cpp
	)
endif()

set(LSL_TESTS lsl_test_exported lsl_test_internal lsl_test_runtime_config lsl_test_resolve_bad_interface lsl_test_resolve_machine lsl_test_resolve_over_tcp lsl_test_resolve_query_port lsl_test_time_config lsl_test_time_receiver lsl_test_inlet_stall lsl_test_keepalive)
if(LSL_LEGACY_CPP_ABI)
	add_executable(lsl_test_legacy_int8 int/legacy_int8.cpp)
	target_link_libraries(lsl_test_legacy_int8 PRIVATE lslobj lslboost catch_main)
	list(APPEND LSL_TESTS lsl_test_legacy_int8)
endif()
foreach(lsltest ${LSL_TESTS})
	add_test(NAME ${lsltest} COMMAND ${lsltest} --wait-for-keypress never)
	if(LSL_INSTALL)
		install(TARGETS ${lsltest} RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
	endif()

#	# Uncomment me if debugging tests on Windows. Commented because it does not work well on CI runners.
#	if(WIN32)
#		# Copy dependencies into build directory to enable debugging builds in Windows.
#		add_custom_command(TARGET ${lsltest}
#			POST_BUILD
#			COMMAND
#				${CMAKE_COMMAND} -E copy_if_different
#					$<TARGET_RUNTIME_DLLS:${lsltest}>
#					$<TARGET_FILE_DIR:${lsltest}>
#			COMMAND_EXPAND_LISTS
#		)
#	endif(WIN32)
endforeach()

if(LSL_INSTALL)
	install(DIRECTORY lslcfgs DESTINATION "${CMAKE_INSTALL_DATADIR}/${PROJECT_NAME}")
endif()
