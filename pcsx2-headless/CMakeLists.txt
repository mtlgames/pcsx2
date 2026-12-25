# Embedded Lua 5.4.7 static library (zero external dependencies)
file(GLOB LUA54_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/lua/*.c")
add_library(pcsx2-lua54 STATIC ${LUA54_SOURCES})
target_include_directories(pcsx2-lua54 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/lua")
if(MSVC)
	target_compile_options(pcsx2-lua54 PRIVATE /W0)
else()
	target_compile_options(pcsx2-lua54 PRIVATE -w)
endif()

add_executable(pcsx2-headless)

if(PACKAGE_MODE)
	install(TARGETS pcsx2-headless DESTINATION ${CMAKE_INSTALL_BINDIR})
else()
	install(TARGETS pcsx2-headless DESTINATION ${CMAKE_SOURCE_DIR}/bin)
endif()

target_sources(pcsx2-headless PRIVATE
	Main.cpp
)

target_include_directories(pcsx2-headless PRIVATE
	"${CMAKE_BINARY_DIR}/common/include"
	"${CMAKE_SOURCE_DIR}/pcsx2"
)

target_link_libraries(pcsx2-headless PRIVATE
	PCSX2_FLAGS
	PCSX2
	pcsx2-lua54
	ZLIB::ZLIB
)
