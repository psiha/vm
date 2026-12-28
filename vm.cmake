# Two library targets:
#
#   psi::vm_containers (psi_vm_containers)
#       The containers (vector, heap_vector, fc_vector, small_vector,
#       strided_vector, the flat maps and sets, ...), their allocators and their
#       out-of-line error functions. It compiles no memory mapping code.
#   psi::vm (psi_vm)
#       Everything: the memory mapping code and the containers that are built on
#       it (vm_vector, mmap_threshold_vector, b_plus_tree). It links
#       psi::vm_containers, so a program that links psi::vm gets both.
#
# A project that wants only the containers sets PSI_VM_CONTAINERS_ONLY before it
# includes this file. Then only psi::vm_containers is defined, this file changes
# no global setting, and the target states what its headers require.
#
# This file fetches nothing. The including project provides the dependencies of
# each target (psi.vm's CMakeLists.txt does that for its own build and for CPM
# consumers):
#   psi_vm_containers - the include directories of psi.build, config_ex and
#       std_fix, and of Boost's Assert, Config, Integer, Sort, StaticAssert
#       and TypeTraits. The mimalloc, dlmalloc, jemalloc and tcmalloc allocator
#       adapters additionally need their allocator's library.
#   psi_vm - err, and the remaining Boost libraries that the mapping code uses.
# A project that links only psi::vm may attach all of them to psi_vm: the source
# files of psi_vm_containers need no dependency to compile.

if ( NOT PSI_VM_CONTAINERS_ONLY )
    # https://gitlab.kitware.com/cmake/cmake/-/issues/25725
    # https://github.com/llvm/llvm-project/issues/83435
    #...and yet and yet...still w/ Clang 19.5 VS 17.14.16
    if ( CMAKE_CXX_COMPILER_ID MATCHES Clang AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT MATCHES MSVC )
        unset( CMAKE_CXX_STANDARD )
        add_compile_options( $<$<COMPILE_LANGUAGE:CXX>:/clang:-std=gnu++2c> )
    else()
        set( CMAKE_CXX_STANDARD 26 )
        if ( MSVC ) # CMAKE_CXX_STANDARD is ignored??
            add_compile_options( -std:c++latest )
        endif()
    endif()
endif()

###################
## psi::vm_containers
###################

# memory.cpp has to be in a static library: a program that defines its functions
# itself replaces the whole file (allocators/memory.hpp).
set( vm_containers_sources
    "${CMAKE_CURRENT_LIST_DIR}/src/allocators/memory.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/containers/errors.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/populate.cpp"
)

add_library( psi_vm_containers STATIC ${vm_containers_sources} )
add_library( psi::vm_containers ALIAS psi_vm_containers )
target_include_directories( psi_vm_containers PUBLIC "${CMAKE_CURRENT_LIST_DIR}/include" )

# PSI_VM_MIMALLOC is read by psi.vm's own build, for its tests. A project that
# includes psi.vm and sets it gets no mimalloc from it.
if ( PSI_VM_MIMALLOC AND NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_LIST_DIR )
    message( WARNING
        "PSI_VM_MIMALLOC is an option for psi.vm's own tests. It does not link "
        "mimalloc to psi.vm's containers, does not make them allocate from it and "
        "does not define PSI_VM_HAS_MIMALLOC. For containers that allocate from "
        "mimalloc, link it to your program and define the functions of "
        "psi/vm/allocators/memory.hpp there (README.md, 'Replacing the allocator')."
    )
endif()

# Optional allocator support: dlmalloc_allocator calls the dlmalloc that the
# compiled Boost.Container library contains.
if ( PSI_VM_DLMALLOC AND TARGET Boost::container )
    target_link_libraries( psi_vm_containers PUBLIC Boost::container )
    target_compile_definitions( psi_vm_containers PUBLIC PSI_VM_HAS_DLMALLOC=1 )
endif()

# Debugger visualizers — Visual Studio and Ninja generators handle .natvis natively;
# CodeLLDB (VSCode) picks them up via CMake Tools target-source discovery.
if ( CMAKE_GENERATOR MATCHES "Visual Studio|Ninja" )
    target_sources( psi_vm_containers PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_LIST_DIR}/psi_vm.natvis>" )
endif()

if ( PSI_VM_CONTAINERS_ONLY )
    # No global setting selects the language standard here, so the target asks
    # for the one its headers need.
    target_compile_features( psi_vm_containers PUBLIC cxx_std_23 )

    # psi.build's build options define the allocation overcommit policy globally.
    # A project that does not include them, or that includes them with
    # PSI_DO_NOT_ADD_DEFAULT_BUILD_FLAGS set, gets the definitions from this
    # target, with psi.build's default policy for the platform unless the project
    # sets PSI_MALLOC_OVERCOMMIT_POLICY.
    if ( NOT DEFINED PSI_common_compile_definitions OR PSI_DO_NOT_ADD_DEFAULT_BUILD_FLAGS )
        set( overcommit_policy "${PSI_MALLOC_OVERCOMMIT_POLICY}" )
        if ( NOT overcommit_policy )
            if ( WIN32 )
                set( overcommit_policy Disabled )
            elseif ( APPLE OR ANDROID )
                set( overcommit_policy Full )
            else()
                set( overcommit_policy Partial )
            endif()
        endif()
        set( noexcept_except_bad_alloc "" )
        if ( overcommit_policy STREQUAL "Full" )
            set( noexcept_except_bad_alloc noexcept )
        endif()
        target_compile_definitions( psi_vm_containers PUBLIC
            PSI_OVERCOMMIT_Disabled=0
            PSI_OVERCOMMIT_Partial=1
            PSI_OVERCOMMIT_Full=2
            PSI_MALLOC_OVERCOMMIT=PSI_OVERCOMMIT_${overcommit_policy}
            PSI_NOEXCEPT_EXCEPT_BADALLOC=${noexcept_except_bad_alloc}
        )
    endif()

    return()
endif()

###################
## psi::vm
###################

# TODO finish and replace file globbing
#set( vm_public_headers
# "${CMAKE_CURRENT_LIST_DIR}/include/psi/vm/mapped_view/guarded_operation.hpp"
# "${CMAKE_CURRENT_LIST_DIR}/include/psi/vm/mapped_view/mapped_view.hpp"
# ...
#)
#set( vm_sources
# ...
# "${CMAKE_CURRENT_LIST_DIR}/src/protection.cpp"
#)
file( GLOB_RECURSE vm_public_headers "${CMAKE_CURRENT_LIST_DIR}/include/*.hpp" )
file( GLOB_RECURSE vm_sources        "${CMAKE_CURRENT_LIST_DIR}/src/*"         )
list( REMOVE_ITEM  vm_sources ${vm_containers_sources} ) # psi_vm_containers compiles these

source_group( TREE ${CMAKE_CURRENT_LIST_DIR}/include/psi/vm FILES ${vm_public_headers} )
source_group( TREE ${CMAKE_CURRENT_LIST_DIR}/src            FILES ${vm_sources}        )

if ( WIN32 )
  set( excluded_impl posix )
else()
  set( excluded_impl win32 )
  set_source_files_properties( ${CMAKE_CURRENT_LIST_DIR}/src/detail/nt.cpp PROPERTIES HEADER_FILE_ONLY true )
endif()
foreach( source ${vm_sources} )
  if ( ${source} MATCHES ${excluded_impl} )
    set_source_files_properties( ${source} PROPERTIES HEADER_FILE_ONLY true )
  endif()
endforeach()

# Users of a file another process owns (mappable_objects/file/users.hpp).
# Off: none of it is compiled, mapping keeps its size and file shrinks carry
# no extra check.
option( PSI_VM_FILE_USERS "Registration of processes that map a file another process owns, and storage that keeps its file length for them" OFF )
if ( NOT PSI_VM_FILE_USERS )
  set_source_files_properties( ${CMAKE_CURRENT_LIST_DIR}/src/mappable_objects/file/users.cpp PROPERTIES HEADER_FILE_ONLY true )
endif()

add_library( psi_vm STATIC ${vm_public_headers} ${vm_sources} )
add_library( psi::vm ALIAS psi_vm )
target_link_libraries( psi_vm PUBLIC psi_vm_containers )
# Public: it changes the layout of mapping, so every user must see the same value.
target_compile_definitions( psi_vm PUBLIC PSI_VM_FILE_USERS=$<BOOL:${PSI_VM_FILE_USERS}> )

if ( CMAKE_SYSTEM_NAME MATCHES "Linux" )
  target_compile_definitions( psi_vm PRIVATE _GNU_SOURCE )
endif()

# Minimum Windows version: Win11 (placeholder VM APIs guaranteed available).
# A project that needs a newer Windows sets PSI_VM_NTDDI_VERSION before it
# includes this file instead of defining NTDDI_VERSION a second time.
if ( WIN32 )
  set( psi_vm_minimum_ntddi_version 0x0A00000E )
  if ( NOT PSI_VM_NTDDI_VERSION )
    set( PSI_VM_NTDDI_VERSION ${psi_vm_minimum_ntddi_version} )
  endif()
  math( EXPR psi_vm_ntddi_version_margin "${PSI_VM_NTDDI_VERSION} - ${psi_vm_minimum_ntddi_version}" )
  if ( psi_vm_ntddi_version_margin LESS 0 )
    message( FATAL_ERROR "PSI_VM_NTDDI_VERSION is ${PSI_VM_NTDDI_VERSION}: psi::vm needs at least ${psi_vm_minimum_ntddi_version}" )
  endif()
  target_compile_definitions( psi_vm PUBLIC NTDDI_VERSION=${PSI_VM_NTDDI_VERSION} )
endif()
