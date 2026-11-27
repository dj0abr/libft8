cmake_minimum_required(VERSION 3.20)
project(libft8 VERSION 0.2.0 LANGUAGES CXX Fortran)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFTW REQUIRED IMPORTED_TARGET fftw3f)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
find_path(FFTW_FORTRAN_INCLUDE fftw3.f03 HINTS ${FFTW_INCLUDE_DIRS} REQUIRED)
find_package(Boost REQUIRED)
find_package(Threads REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)
if(NOT CMAKE_Fortran_COMPILER_ID STREQUAL "GNU")
  message(FATAL_ERROR "Der WSJT-X-Codec benötigt GNU Fortran.")
endif()

include(vendor/wsjtx/sources.cmake)
include(cmake/Wsjtx.cmake)
add_library(wsjtx_codec STATIC ${WSJTX_SOURCES} ${WSJTX_GENERATED}
  src/codec_budget.f90 src/codec_bridge.f90)
set_target_properties(wsjtx_codec PROPERTIES POSITION_INDEPENDENT_CODE ON
  Fortran_MODULE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/modules")
target_include_directories(wsjtx_codec PRIVATE vendor/wsjtx/lib vendor/wsjtx/lib/ft8 vendor/wsjtx/lib/ft4
  "${CMAKE_CURRENT_BINARY_DIR}/modules" "${FFTW_FORTRAN_INCLUDE}" ${Boost_INCLUDE_DIRS})
target_compile_options(wsjtx_codec PRIVATE
  $<$<COMPILE_LANGUAGE:Fortran>:-fallow-argument-mismatch;-ffree-line-length-none>)
target_link_libraries(wsjtx_codec PUBLIC PkgConfig::FFTW)

add_library(libft8 SHARED src/codec.cpp src/message.cpp src/engine.cpp src/logbook.cpp src/qrz.cpp)
add_library(libft8::libft8 ALIAS libft8)
set_target_properties(libft8 PROPERTIES OUTPUT_NAME ft8 VERSION ${PROJECT_VERSION} SOVERSION 1)
target_compile_features(libft8 PUBLIC cxx_std_20)
target_include_directories(libft8 PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_options(libft8 PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(libft8 PRIVATE LIBFT8_VERSION="${PROJECT_VERSION}")
target_link_options(libft8 PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
target_link_libraries(libft8 PRIVATE wsjtx_codec nlohmann_json::nlohmann_json Threads::Threads PkgConfig::CURL)

install(TARGETS libft8 EXPORT libft8Targets LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
set(package_dir "${CMAKE_INSTALL_LIBDIR}/cmake/libft8")
install(EXPORT libft8Targets NAMESPACE libft8:: DESTINATION "${package_dir}")
configure_package_config_file(cmake/libft8Config.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/libft8Config.cmake" INSTALL_DESTINATION "${package_dir}")
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/libft8ConfigVersion.cmake"
  COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/libft8Config.cmake"
  "${CMAKE_CURRENT_BINARY_DIR}/libft8ConfigVersion.cmake" DESTINATION "${package_dir}")
install(FILES COPYING vendor/wsjtx/AUTHORS DESTINATION "${CMAKE_INSTALL_DATAROOTDIR}/doc/libft8")

include(CTest)
if(BUILD_TESTING)
  add_executable(engine-test tests/engine.cpp)
  target_link_libraries(engine-test PRIVATE libft8::libft8)
  add_test(NAME engine COMMAND engine-test)
  add_executable(qso-replay tests/qso_replay.cpp)
  target_link_libraries(qso-replay PRIVATE libft8::libft8)
  add_test(NAME qso-replay COMMAND qso-replay)
  add_executable(logbook-test tests/logbook.cpp)
  target_include_directories(logbook-test PRIVATE src)
  target_link_libraries(logbook-test PRIVATE libft8::libft8)
  add_test(NAME logbook COMMAND logbook-test)
  set_tests_properties(engine logbook PROPERTIES TIMEOUT 30)
  set_tests_properties(qso-replay PROPERTIES TIMEOUT 60)
endif()

