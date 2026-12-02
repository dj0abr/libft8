cmake_minimum_required(VERSION 3.20)
project(libft8 VERSION 0.3.2 LANGUAGES CXX Fortran)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(GenerateExportHeader)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFTW REQUIRED IMPORTED_TARGET fftw3f)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)
find_path(FFTW_FORTRAN_INCLUDE fftw3.f03 HINTS ${FFTW_INCLUDE_DIRS} REQUIRED)
find_package(Boost CONFIG QUIET)
if(NOT Boost_FOUND)
  find_package(Boost REQUIRED)
endif()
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

set(logbook_sources src/message.cpp src/logbook.cpp src/qrz.cpp)
set(logbook_dependencies nlohmann_json::nlohmann_json Threads::Threads PkgConfig::CURL)
add_library(libft8 SHARED src/codec.cpp src/engine.cpp ${logbook_sources})
add_library(libft8::libft8 ALIAS libft8)
set_target_properties(libft8 PROPERTIES OUTPUT_NAME ft8 VERSION ${PROJECT_VERSION} SOVERSION 2)
generate_export_header(libft8 EXPORT_FILE_NAME include/libft8/export.hpp)
target_compile_features(libft8 PUBLIC cxx_std_20)
target_include_directories(libft8 PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_options(libft8 PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(libft8 PRIVATE LIBFT8_VERSION="${PROJECT_VERSION}")
if(WIN32)
  target_compile_definitions(libft8 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(libft8 PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
endif()
target_link_libraries(libft8 PRIVATE wsjtx_codec ${logbook_dependencies})

install(TARGETS libft8 EXPORT libft8Targets
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/libft8/libft8.hpp "${CMAKE_CURRENT_BINARY_DIR}/include/libft8/export.hpp"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/libft8")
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
  if(WIN32)
    # This unit test exercises private logbook and QRZ symbols.
    target_sources(logbook-test PRIVATE ${logbook_sources})
    target_include_directories(logbook-test PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/include")
    target_compile_features(logbook-test PRIVATE cxx_std_20)
    target_compile_definitions(logbook-test PRIVATE LIBFT8_STATIC_DEFINE
      LIBFT8_VERSION="${PROJECT_VERSION}" WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(logbook-test PRIVATE ${logbook_dependencies})
  else()
    target_link_libraries(logbook-test PRIVATE libft8::libft8)
  endif()
  add_test(NAME logbook COMMAND logbook-test)
  add_executable(codec-test examples/loopback.cpp)
  target_link_libraries(codec-test PRIVATE libft8::libft8)
  add_test(NAME codec COMMAND codec-test --self-test "${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  set_tests_properties(codec PROPERTIES TIMEOUT 45)
  set_tests_properties(engine logbook PROPERTIES TIMEOUT 30)
  set_tests_properties(qso-replay PROPERTIES TIMEOUT 60)
endif()

