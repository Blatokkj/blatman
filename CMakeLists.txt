cmake_minimum_required(VERSION 3.20)

project(blatman
    VERSION 1.0
    LANGUAGES CXX
)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "/usr" CACHE PATH "Destino de instalação" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Descobre automaticamente todos os fontes C++ do projeto,
# incluindo qualquer subdiretório de src/.
file(GLOB_RECURSE BLATMAN_SOURCES
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES false
    "${PROJECT_SOURCE_DIR}/src/*.cpp"
)

find_package(nlohmann_json 3.6.0 REQUIRED)
find_package(OpenSSL REQUIRED)

add_executable(blatman ${BLATMAN_SOURCES})

target_include_directories(blatman PRIVATE
    "${PROJECT_SOURCE_DIR}/include"
)

target_link_libraries(blatman PRIVATE
    nlohmann_json::nlohmann_json
    OpenSSL::Crypto
)

install(TARGETS blatman
    RUNTIME DESTINATION bin
)
