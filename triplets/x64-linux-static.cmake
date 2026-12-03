set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Linux)

# Release libraries only: vcpkg builds no debug half. A Debug build of the
# project links these release libraries.
set(VCPKG_BUILD_TYPE release)
