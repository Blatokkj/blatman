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

# Descobre automaticamente todos os fontes do projeto.
# CONFIGURE_DEPENDS faz o CMake reconfigurar quando novos .cpp forem adicionados.
file(GLOB_RECURSE BLATMAN_CORE_SOURCES
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES false
    "${PROJECT_SOURCE_DIR}/src/*.cpp"
)

# main.cpp pertence exclusivamente ao executável.
# Os demais fontes são compartilhados pelo executável e pelos testes.
list(REMOVE_ITEM BLATMAN_CORE_SOURCES
    "${PROJECT_SOURCE_DIR}/src/main.cpp"
)

# O manifesto monolítico foi substituído pela implementação modular.
# Evita compilar simultaneamente as implementações antigas e novas.
list(REMOVE_ITEM BLATMAN_CORE_SOURCES
    "${PROJECT_SOURCE_DIR}/src/operations/installation/installManifest.cpp"
)

find_package(nlohmann_json 3.6.0 REQUIRED)
find_package(OpenSSL REQUIRED)

add_executable(blatman
    "${PROJECT_SOURCE_DIR}/src/main.cpp"
    ${BLATMAN_CORE_SOURCES}
)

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

option(BUILD_TESTING "Compilar testes de regressao" OFF)

include(CTest)

if(BUILD_TESTING)
    add_executable(blatman-manifest-test
        "${PROJECT_SOURCE_DIR}/tests/manifest_test.cpp"
        ${BLATMAN_CORE_SOURCES}
    )

    target_include_directories(blatman-manifest-test PRIVATE
        "${PROJECT_SOURCE_DIR}/include"
    )

    target_link_libraries(blatman-manifest-test PRIVATE
        nlohmann_json::nlohmann_json
        OpenSSL::Crypto
    )

    add_test(
        NAME manifest_unit
        COMMAND $<TARGET_FILE:blatman-manifest-test>
    )
endif()
