cmake_minimum_required(VERSION 3.20)

project(blatman
  VERSION 1.0
  LANGUAGES CXX
)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Destino de instalacao" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
  "${PROJECT_SOURCE_DIR}/src/*.cpp"
)

find_package(nlohmann_json 3.6.0 REQUIRED)
find_package(OpenSSL REQUIRED)

add_executable(blatman ${SOURCES})
target_link_libraries(blatman PRIVATE
  nlohmann_json::nlohmann_json
  OpenSSL::Crypto
)

target_include_directories(blatman PRIVATE
  ${PROJECT_SOURCE_DIR}/include
)

install(TARGETS blatman
  RUNTIME DESTINATION bin
)

option(BUILD_TESTING "Compilar testes de regressao" OFF)
include(CTest)
if(BUILD_TESTING)
  add_executable(blatman-manifest-test
    tests/manifest_test.cpp
    src/operations/installation/installTransaction.cpp
    src/operations/installation/installManifest.cpp
    src/operations/installation/base/baseInstall.cpp
    src/shell.cpp
  )
  target_include_directories(blatman-manifest-test PRIVATE
    ${PROJECT_SOURCE_DIR}/include
  )
  target_link_libraries(blatman-manifest-test PRIVATE
    nlohmann_json::nlohmann_json
    OpenSSL::Crypto
  )

  add_test(NAME manifest_unit COMMAND $<TARGET_FILE:blatman-manifest-test>)
endif()
