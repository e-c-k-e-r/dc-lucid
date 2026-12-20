cmake_minimum_required( VERSION 3.16 )
project( lucid VERSION 0.1.0 LANGUAGES C CXX )

set( CMAKE_C_STANDARD 11 )
set( CMAKE_C_STANDARD_REQUIRED ON )
set( CMAKE_CXX_STANDARD 17 )
set( CMAKE_CXX_STANDARD_REQUIRED ON )
set( CMAKE_EXPORT_COMPILE_COMMANDS ON )

# The PC's build (the host tools, the tests), or the console's (KallistiOS's toolchain: -DCMAKE_TOOLCHAIN_FILE=$KOS_CMAKE_TOOLCHAIN)
if ( CMAKE_SYSTEM_NAME STREQUAL "dreamcast" )
	set( LUCID_CONSOLE ON )
else()
	set( LUCID_CONSOLE OFF )
endif()
if ( CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR AND NOT LUCID_CONSOLE )
	set( LUCID_TOP_LEVEL ON )
else()
	set( LUCID_TOP_LEVEL OFF )
endif()
option( LUCID_TESTS "the tests" ${LUCID_TOP_LEVEL} )

# the link (framing, checksums, resends, sessions): freestanding, the same on both ends
add_library( lucid_core STATIC src/core/framing.c src/core/link.c )
target_include_directories( lucid_core PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include> )
target_compile_options( lucid_core PRIVATE -Wall -Wextra -Wno-unused-parameter )
add_library( lucid::core ALIAS lucid_core )

# the console's stub and its loader: no OS, so the compiler itself (not KallistiOS's wrapper, which adds its libraries and start), its
# headers for their types only
if ( LUCID_CONSOLE )
	set( LUCID_BAUD 781250 CACHE STRING "the stub's baud, and so its disc's and its programs' (781250 and 1562500 are exact)" )
	set( SH_GCC ${KOS_CC_BASE}/bin/sh-elf-gcc )
	set( SH_OBJCOPY ${KOS_CC_BASE}/bin/sh-elf-objcopy )
	set( BARE_FLAGS -ml -m4-single -Os -ffreestanding -fno-builtin -nostdlib -nostartfiles -fno-PIC -fno-PIE -Wall -Wextra -Wno-unused-parameter -Wno-type-limits
		-DLUCID_MAX_WINDOW=4 -DLUCID_BAUD=${LUCID_BAUD} -D__DREAMCAST__ -D_arch_dreamcast=1 -D_arch_sub_pristine=1
		-I${PROJECT_SOURCE_DIR}/include -isystem ${KOS_BASE}/include -isystem ${KOS_BASE}/kernel/arch/dreamcast/include )
	set( STUB_SOURCES ${PROJECT_SOURCE_DIR}/src/stub/start.S ${PROJECT_SOURCE_DIR}/src/stub/stub.c ${PROJECT_SOURCE_DIR}/src/stub/screen.c ${PROJECT_SOURCE_DIR}/src/core/link.c ${PROJECT_SOURCE_DIR}/src/core/framing.c )
	add_custom_command( OUTPUT stub.elf stub.bin
		COMMAND ${SH_GCC} ${BARE_FLAGS} -T ${PROJECT_SOURCE_DIR}/src/stub/stub.ld ${STUB_SOURCES} -lgcc -o stub.elf
		COMMAND ${SH_OBJCOPY} -O binary stub.elf stub.bin
		DEPENDS ${STUB_SOURCES} ${PROJECT_SOURCE_DIR}/src/stub/screen.h ${PROJECT_SOURCE_DIR}/src/stub/stub.ld ${PROJECT_SOURCE_DIR}/src/console/scif.h ${PROJECT_SOURCE_DIR}/include/lucid/core.h ${PROJECT_SOURCE_DIR}/include/lucid/messages.h
		COMMENT "the stub" )
	add_custom_command( OUTPUT lucid-loader.elf
		COMMAND ${SH_GCC} ${BARE_FLAGS} -Wa,-I${CMAKE_CURRENT_BINARY_DIR} -T ${PROJECT_SOURCE_DIR}/src/loader/loader.ld ${PROJECT_SOURCE_DIR}/src/loader/loader.S -o lucid-loader.elf
		DEPENDS stub.bin ${PROJECT_SOURCE_DIR}/src/loader/loader.S ${PROJECT_SOURCE_DIR}/src/loader/loader.ld
		COMMENT "the loader" )
	add_custom_target( loader ALL DEPENDS lucid-loader.elf )
	# lucid in a KallistiOS program: liblucid.a (the core in it), for the programs that want the link while they run
	add_library( lucid STATIC src/console/lucid.c src/core/framing.c src/core/link.c )
	target_include_directories( lucid PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include> )
	target_compile_options( lucid PRIVATE -Wall -Wextra -Wno-unused-parameter )
	install( TARGETS lucid ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} )
	install( FILES include/lucid/lucid.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lucid )
	add_executable( lucid-program tests/console/program.c )
	set_target_properties( lucid-program PROPERTIES SUFFIX ".elf" )
	target_link_libraries( lucid-program PRIVATE lucid )
	target_compile_options( lucid-program PRIVATE -g )
	# (what is on the controller ports, and what comes from it)
	add_executable( lucid-maple tests/console/maple.c )
	set_target_properties( lucid-maple PROPERTIES SUFFIX ".elf" )
	target_link_libraries( lucid-maple PRIVATE lucid )
	# (a KallistiOS program that knows nothing of lucid, for the stub to run)
	add_executable( lucid-hello tests/console/hello.c )
	set_target_properties( lucid-hello PROPERTIES SUFFIX ".elf" )
	add_executable( lucid-loop tests/console/loop.c )
	set_target_properties( lucid-loop PROPERTIES SUFFIX ".elf" )
	add_executable( lucid-gdb tests/console/gdb.c )
	set_target_properties( lucid-gdb PROPERTIES SUFFIX ".elf" )
	target_compile_options( lucid-gdb PRIVATE -g -O0 )
endif()

# the PC's tools: the daemon and its commands
if ( NOT LUCID_CONSOLE )
	find_package( Threads REQUIRED )
	add_library( lucid_host STATIC src/host/platform.cpp src/host/serial.cpp src/host/files.cpp src/host/program.cpp src/host/daemon.cpp )
	target_link_libraries( lucid_host PUBLIC lucid::core Threads::Threads )
	if ( WIN32 )
		target_link_libraries( lucid_host PUBLIC ws2_32 )
	endif()
	target_compile_options( lucid_host PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers )
	add_executable( lucid src/host/main.cpp )
	target_link_libraries( lucid PRIVATE lucid_host )
	install( TARGETS lucid RUNTIME DESTINATION bin )
endif()

if ( LUCID_TESTS )
	enable_testing()
	add_executable( test_core tests/test_core.cpp )
	target_link_libraries( test_core PRIVATE lucid::core )
	target_compile_options( test_core PRIVATE -Wall -Wextra -Wno-unused-parameter )
	add_test( NAME core COMMAND test_core )
	if ( NOT WIN32 )
		add_executable( test_host tests/test_host.cpp )
		target_link_libraries( test_host PRIVATE lucid_host )
		target_compile_options( test_host PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers )
		add_test( NAME host COMMAND test_host )
	endif()
endif()
