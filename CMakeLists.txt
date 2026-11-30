cmake_minimum_required( VERSION 3.27.0 )

# A consumer that wants only the containers (psi::vm_containers) turns this on,
# for example through CPMAddPackage's OPTIONS. This file then downloads only the
# containers' dependencies, uses only their headers, and stops before any global
# setting. The consumer therefore keeps its own compiler and linker flags,
# standard library and global definitions.
option( PSI_VM_CONTAINERS_ONLY "Configure only psi::vm_containers (no memory mapping, no global build settings)" OFF )

set( psi_vm_languages C CXX )
if ( PSI_VM_CONTAINERS_ONLY )
    set( psi_vm_languages CXX ) # the containers need no C compiler
endif()
project( vm LANGUAGES ${psi_vm_languages} )

###################
## Deps
###################

# Download CPM.cmake

file(
  DOWNLOAD
  https://github.com/cpm-cmake/CPM.cmake/releases/latest/download/get_cpm.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/cmake/get_cpm.cmake
)
set( CPM_SOURCE_CACHE "${CMAKE_CURRENT_BINARY_DIR}/deps" )

# :wat: GH CI. This overwrites a global cache entry, so a containers only
# configure skips it and leaves the consumer's choice of git alone.
if ( APPLE AND NOT PSI_VM_CONTAINERS_ONLY )
    set( GIT_EXECUTABLE /usr/bin/git CACHE FILEPATH "Path to git executable" FORCE )
    message( STATUS "Using git: ${GIT_EXECUTABLE}" )
    execute_process( COMMAND ${GIT_EXECUTABLE} --version OUTPUT_VARIABLE GIT_VERSION_OUTPUT )
    message( STATUS "Git version: ${GIT_VERSION_OUTPUT}" )
endif()

include( ${CMAKE_CURRENT_BINARY_DIR}/cmake/get_cpm.cmake )


# Add packages

set( boost_ver boost-1.90.0 )

# The containers' dependencies. A containers only configure downloads them without
# adding them as CMake projects.
set( containers_dependency_mode DOWNLOAD_ONLY ${PSI_VM_CONTAINERS_ONLY} )
CPMAddPackage( URI "gh:boostorg/static_assert#${boost_ver}" ${containers_dependency_mode} ) # Boost::core and Boost.Integer dependency
CPMAddPackage( URI "gh:boostorg/config#${boost_ver}"        ${containers_dependency_mode} ) # Boost::core dependency
CPMAddPackage( URI "gh:boostorg/type_traits#${boost_ver}"   ${containers_dependency_mode} ) # Boost::utility and Boost.Sort dependency
CPMAddPackage( URI "gh:boostorg/assert#${boost_ver}"        ${containers_dependency_mode} )
CPMAddPackage( URI "gh:boostorg/integer#${boost_ver}"       ${containers_dependency_mode} )

# Boost.Sort: sort.hpp takes pdqsort and pdqsort_branchless from it, and
# sort_keys_radix.hpp takes spreadsort from it, whose header reaches into
# Boost.Range (and through it Boost.MPL and Boost.Iterator). Only their headers
# are used, and their CMake targets would require the rest of Boost.Range's
# dependency tree, so they are fetched without being added as projects and only
# their include directories are published (see target_include_directories below).
# Of these four libraries the containers need only Boost.Sort:
# sort_keys_radix.hpp, which also needs the other three, comes with the full
# library.
CPMAddPackage( URI "gh:boostorg/sort#${boost_ver}"     DOWNLOAD_ONLY YES )

CPMAddPackage( URI "gh:psiha/config_ex#master" ${containers_dependency_mode} )
CPMAddPackage( URI "gh:psiha/std_fix#master"   ${containers_dependency_mode} )
CPMAddPackage( URI "gh:psiha/build#master"     ${containers_dependency_mode} ) # PSI_COLD

# Attaches the containers' dependencies to their target. psi::vm gets them through
# its link to that target. Headers taken without their package's CMake target are
# system headers, as the ones such targets publish are.
function( psi_vm_attach_containers_dependencies )
    target_include_directories( psi_vm_containers PUBLIC
        "${build_SOURCE_DIR}/include"
        "${config_ex_SOURCE_DIR}/include"
        "${std_fix_SOURCE_DIR}/include" # vm::vector uses it (in a header)
    )
    foreach( library IN ITEMS assert config integer sort static_assert type_traits )
        target_include_directories( psi_vm_containers SYSTEM PUBLIC "${${library}_SOURCE_DIR}/include" )
    endforeach()
endfunction()

if ( PSI_VM_CONTAINERS_ONLY )
    include( vm.cmake )
    psi_vm_attach_containers_dependencies()
    return()
endif()

# Only dlmalloc_allocator needs Boost.Container: it calls the dlmalloc that the
# compiled Boost.Container library contains.
option( PSI_VM_DLMALLOC "Enable dlmalloc allocator wrapper (pulls and builds Boost.Container)" OFF )
if ( PSI_VM_DLMALLOC AND NOT TARGET Boost::container )
    CPMAddPackage( "gh:boostorg/intrusive#${boost_ver}" ) # Boost::container dependency
    CPMAddPackage( "gh:boostorg/move#${boost_ver}"      ) # Boost::container dependency
    CPMAddPackage( "gh:boostorg/container#${boost_ver}" )
endif()

# The dependencies of the rest of the library
CPMAddPackage( "gh:boostorg/throw_exception#${boost_ver}" ) # Boost::core dependency
CPMAddPackage( "gh:boostorg/io#${boost_ver}"              ) # Boost::utility dependency
CPMAddPackage( "gh:boostorg/predef#${boost_ver}"          ) # Boost::winapi dependency
CPMAddPackage( "gh:boostorg/core#${boost_ver}"            )
CPMAddPackage( "gh:boostorg/preprocessor#${boost_ver}"    )
CPMAddPackage( "gh:boostorg/stl_interfaces#${boost_ver}"  )
CPMAddPackage( "gh:boostorg/winapi#${boost_ver}"          )
CPMAddPackage( "gh:boostorg/utility#${boost_ver}"         )

CPMAddPackage( URI "gh:boostorg/range#${boost_ver}"    DOWNLOAD_ONLY YES )
CPMAddPackage( URI "gh:boostorg/mpl#${boost_ver}"      DOWNLOAD_ONLY YES ) # Boost.Range dependency
CPMAddPackage( URI "gh:boostorg/iterator#${boost_ver}" DOWNLOAD_ONLY YES ) # Boost.Range dependency

CPMAddPackage( "gh:psiha/err#master" )

if ( ${CMAKE_SYSTEM_NAME} MATCHES "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang" )
    set( PSI_USE_LINKER "lld" ) # for thinlto-cache-dir support
endif()
include( ${build_SOURCE_DIR}/build_options.cmake )

if ( NOT ( MSVC AND GitHubCIRun ) ) # the related wrkrnd in gh-actions.yml does not work so...
    #PSI_add_compile_options( Debug ${PSI_compiler_runtime_sanity_checks} )
    #PSI_add_link_options   ( Debug ${PSI_linker_runtime_sanity_checks}   )
endif()

PSI_add_compile_options( Release ${PSI_compiler_LTO} ${PSI_compiler_optimize_for_size} ${PSI_compiler_disable_thread_safe_init} ${PSI_compiler_fastmath} ${PSI_compiler_debug_symbols} )

if ( WIN32 )
  add_compile_definitions( WIN32_LEAN_AND_MEAN NOMINMAX NOCOMM )
endif()
add_compile_definitions( BOOST_ALL_NO_LIB )

if ( ${CMAKE_SYSTEM_NAME} MATCHES "Linux" )
    PSI_add_link_options( Release -flto ) # lld does not seem to be enough
    if ( CMAKE_CXX_COMPILER_ID MATCHES "Clang" )
        # Clang builds here select libc++ rather than the platform default, so
        # confirm it is actually installed: otherwise the first header compiled
        # fails with a bare "'version' file not found", which points at the
        # precompiled header instead of at the missing runtime.
        include( CheckCXXSourceCompiles )
        set( CMAKE_REQUIRED_FLAGS "-stdlib=libc++" )
        check_cxx_source_compiles( "#include <version>\nint main() { return 0; }" PSI_VM_LIBCXX_USABLE )
        unset( CMAKE_REQUIRED_FLAGS )
        if ( NOT PSI_VM_LIBCXX_USABLE )
            message( FATAL_ERROR
                "psi::vm selects libc++ for Clang builds, but '-stdlib=libc++' cannot compile "
                "#include <version>. Install the libc++ runtime matching this Clang "
                "(e.g. the 'libc++-<N>-dev' and 'libc++abi-<N>-dev' packages for Clang <N>), "
                "then reconfigure." )
        endif()
        add_compile_options( -stdlib=libc++ )
        # Needed under WSL for some reason?
        PSI_add_link_options( Debug      -lc++ -lc++abi -lm -lubsan )
        PSI_add_link_options( DevRelease -lc++ -lc++abi -lm -lubsan )
        PSI_add_link_options( Release    -lc++ -lc++abi -lm         )
    else() # GCC: uses libstdc++ by default
        add_compile_options(
            -Wno-attributes              # silence warnings for [[ clang::trivial_abi ]], [[ msvc::noalias ]], etc.
            -Wno-shadow                  # too many inherited-member vs parameter-name collisions in b+tree.hpp
            -Wno-strict-aliasing         # reinterpret_cast in mapped_view.cpp (intentional type punning)
            -Wno-dangling-else           # if/else in EXPECT_* macros from GTest
            -Wno-missing-field-initializers # designated initializer on C structs
        )
        PSI_add_link_options( Debug      -lubsan )
        PSI_add_link_options( DevRelease -lubsan )
    endif()
else()
    set( CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE true )
    PSI_add_link_options( Release ${PSI_linker_LTO} )
endif()


###################
## Target(s)
###################

# Default to ON for standalone builds (testing), OFF when included from host project
set( PSI_VM_MIMALLOC_DEFAULT ON )
if ( NOT PROJECT_IS_TOP_LEVEL )
    set( PSI_VM_MIMALLOC_DEFAULT OFF )
endif()

option( PSI_VM_MIMALLOC  "Pull and build mimalloc (Microsoft) allocator"  ${PSI_VM_MIMALLOC_DEFAULT} )
option( PSI_VM_JEMALLOC  "Enable jemalloc allocator wrapper"              OFF )
option( PSI_VM_TCMALLOC  "Enable tcmalloc (Google) allocator wrapper"     OFF )

include( vm.cmake )
psi_vm_attach_containers_dependencies()
include( module.cmake )

target_link_libraries( psi_vm PUBLIC
  Boost::core
  Boost::assert
  Boost::integer
  Boost::preprocessor
  Boost::stl_interfaces
  Boost::winapi
  Boost::utility
)

target_include_directories( psi_vm PUBLIC
  "${err_SOURCE_DIR}/include"
)
# System headers, as above (see the Boost.Sort note)
target_include_directories( psi_vm SYSTEM PUBLIC
  "${range_SOURCE_DIR}/include"
  "${mpl_SOURCE_DIR}/include"
  "${iterator_SOURCE_DIR}/include"
)

target_precompile_headers( psi_vm PUBLIC src/pch.hpp )


###################
## Optional allocator backends
###################

if ( PSI_VM_MIMALLOC AND NOT TARGET mimalloc-static )
    include( FetchContent )
    set( MI_OVERRIDE     OFF CACHE BOOL "" FORCE )
    set( MI_BUILD_SHARED OFF CACHE BOOL "" FORCE )
    set( MI_BUILD_TESTS  OFF CACHE BOOL "" FORCE )
    set( MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE )
    FetchContent_Declare( mimalloc GIT_REPOSITORY https://github.com/microsoft/mimalloc.git GIT_TAG v3.5.4 GIT_SHALLOW TRUE )
    FetchContent_MakeAvailable( mimalloc )
endif()

if ( PSI_VM_MIMALLOC AND TARGET mimalloc-static )
    target_link_libraries( psi_vm_containers PUBLIC mimalloc-static )
    target_compile_definitions( psi_vm_containers PUBLIC PSI_VM_HAS_MIMALLOC=1 )
endif()


###################
## Testing
###################

enable_testing()
add_subdirectory( "${PROJECT_SOURCE_DIR}/test" )
