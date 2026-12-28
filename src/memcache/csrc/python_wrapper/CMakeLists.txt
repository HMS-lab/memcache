file(GLOB SOURCES "*.cpp")
set(PYTHON_PACKAGE_NAME "_pymmc")

find_package(pybind11 REQUIRED)

if (CMAKE_BUILD_TYPE STREQUAL "PROFILING")
    # Otherwise pybind11 strips the extension after linking custom build types.
    pybind11_add_module(_pymmc NO_EXTRAS ${SOURCES} pymmc.cpp)
else ()
    pybind11_add_module(_pymmc ${SOURCES} pymmc.cpp)
endif ()

target_link_libraries(_pymmc PUBLIC mmc_shared)

install(TARGETS _pymmc
        LIBRARY DESTINATION ${TARGET_INSTALL_DIR}/memcache/lib64
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
)
