# Create main library
#  It contains one source with the version info string because some generators require it.
#  The remaining source code is built in the lslobj target and later linked into this library.
set_source_files_properties("src/buildinfo.cpp"
        PROPERTIES COMPILE_DEFINITIONS
        LSL_LIBRARY_INFO_STR="${LSL_VERSION_INFO}/link:${LSL_LIB_TYPE}"
)
add_library(lsl ${LSL_LIB_TYPE} src/buildinfo.cpp)
add_library(LSL::lsl ALIAS lsl)
set_target_properties(lsl PROPERTIES FOLDER "liblsl")

# Configure main library

# Some naming metadata for export
set_target_properties(lsl PROPERTIES
        VERSION ${liblsl_VERSION_MAJOR}.${liblsl_VERSION_MINOR}.${liblsl_VERSION_PATCH}
        SOVERSION ${LSL_ABI_VERSION}
)
if(LSL_FORCE_FANCY_LIBNAME)
    math(EXPR lslplatform "8 * ${CMAKE_SIZEOF_VOID_P}")
    set_target_properties(lsl PROPERTIES
            PREFIX ""
            OUTPUT_NAME "liblsl${lslplatform}"
            DEBUG_POSTFIX "-debug"
    )
endif()

# Link lslobj, which contains the bulk of the library code and linkages, and external dependencies.
# Note: We link PRIVATE because lslobj exposes extra symbols that are not part of the public API
#  but are used by the internal tests.
# Note: We use BUILD_INTERFACE to avoid requiring lslobj in the export set - the object library's
#  objects are linked directly into lsl, so consumers don't need lslobj.
#
# Also link external dependencies directly to lsl so they are included in the link
# interface for static consumers.
target_link_libraries(lsl PRIVATE $<BUILD_INTERFACE:lslobj> ${lsllinklibs})

# Export only the C API from ELF shared libraries. Hidden visibility doesn't reach a statically
# linked C++ runtime (Android's default c++_static, the armhf legacy build's -static-libstdc++):
# exported, its symbols can bind to another library in the process and mix two runtime versions.
if(NOT LSL_BUILD_STATIC AND UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    set(_lsl_exports "${CMAKE_CURRENT_SOURCE_DIR}/cmake/lsl_exports.map")
    target_link_options(lsl PRIVATE "LINKER:--version-script=${_lsl_exports}")
    set_property(TARGET lsl APPEND PROPERTY LINK_DEPENDS "${_lsl_exports}")
endif()

# Set the include directories for the lsl target.
# Note: We had to link lslobj as a PRIVATE dependency, therefore we must manually expose the include directories
if(APPLE AND LSL_FRAMEWORK)
    # For frameworks, the install interface needs to point into the framework bundle
    set(LSL_INSTALL_INTERFACE_INCLUDE_DIR "${CMAKE_INSTALL_FRAMEWORK_DIR}/lsl.framework/Headers")
else()
    set(LSL_INSTALL_INTERFACE_INCLUDE_DIR "${CMAKE_INSTALL_INCLUDEDIR}")
endif()
target_include_directories(lsl
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${LSL_INSTALL_INTERFACE_INCLUDE_DIR}>
)

# Set compile definitions for lsl
target_compile_definitions(lsl
    PUBLIC
        # LIBLSL_C_API (lsl/common.h): no decoration for static builds, dllimport for consumers
        # of a shared build. liblsl itself gets LIBLSL_EXPORTS from lslobj.
        $<$<BOOL:${LSL_BUILD_STATIC}>:LIBLSL_STATIC>
        # don't use #pragma(lib) in MSVC builds. TODO: Maybe this can be inherited from lslobj or removed on lslobj?
        $<$<CXX_COMPILER_ID:MSVC>:LSLNOAUTOLINK>
)

# Extra configuration for Apple targets -- set xcode attributes
if(APPLE)
    set_target_properties(lsl PROPERTIES
            XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "org.labstreaminglayer.liblsl"
    )
    # If environment variables are set for Apple Development Team and Code Sign Identity then add these to the target
    # -> if `-G Xcode` generator is used then Xcode will use these variables to sign the framework.
    # Note, however, that it is likely that the build products will be modified post-build, invalidating the signature,
    #  so post-hoc signing will be required. Nevertheless, this is useful for initial signing and normal Xcode workflow.
    if(DEFINED ENV{APPLE_DEVELOPMENT_TEAM} AND DEFINED ENV{APPLE_CODE_SIGN_IDENTITY_APP})
        set_target_properties(lsl PROPERTIES
                XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY $ENV{APPLE_CODE_SIGN_IDENTITY_APP}
                XCODE_ATTRIBUTE_DEVELOPMENT_TEAM $ENV{APPLE_DEVELOPMENT_TEAM}
                XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Manual"
                XCODE_ATTRIBUTE_DEPLOYMENT_POSTPROCESSING YES   # this is needed for strip symbols
                XCODE_ATTRIBUTE_OTHER_CODE_SIGN_FLAGS "--deep"
        )
    endif()
    # Configure Apple Framework
    if(LSL_FRAMEWORK)
        # Copy the headers into the bundle (Headers/, keeping the lsl/ subfolder) at build
        # time, so build-tree and installed frameworks are complete and correctly signed.
        target_sources(lsl PRIVATE ${lslheaders})
        foreach(_hdr IN LISTS lslheaders)
            get_filename_component(_hdr_dir "${_hdr}" DIRECTORY)
            string(REGEX REPLACE "^include" "Headers" _hdr_dir "${_hdr_dir}")
            set_source_files_properties(${_hdr} PROPERTIES MACOSX_PACKAGE_LOCATION "${_hdr_dir}")
        endforeach()
        set_target_properties(lsl PROPERTIES
                FRAMEWORK TRUE
                FRAMEWORK_VERSION A  # Ignored on iOS
                MACOSX_FRAMEWORK_IDENTIFIER "org.labstreaminglayer.liblsl"
                MACOSX_FRAMEWORK_SHORT_VERSION_STRING "${liblsl_VERSION_MAJOR}.${liblsl_VERSION_MINOR}"
                MACOSX_FRAMEWORK_BUNDLE_VERSION ${PROJECT_VERSION}
                XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS "${CMAKE_CURRENT_SOURCE_DIR}/lsl.entitlements"
        )
    endif(LSL_FRAMEWORK)
endif(APPLE)
