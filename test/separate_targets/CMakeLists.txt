# psi::vm_sorting and psi::vm_containers without the rest of psi.vm.
#
# This is a project of its own: with PSI_VM_CONTAINERS_ONLY psi.vm's configure
# stops before it adds its test directory.

cmake_minimum_required( VERSION 3.27.0 )
project( psi_vm_separate_targets LANGUAGES CXX )

set( PSI_VM_CONTAINERS_ONLY ON )
get_filename_component( vm_dir "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE )
add_subdirectory( "${vm_dir}" vm )
enable_testing()

# Every header under include/ is in one of three lists: the PSI_VM_HEADERS of one
# of the two targets, or this one of the headers that need psi::vm.
set( vm_only_headers
    psi/vm/allocation.hpp
    psi/vm/protection.hpp
    psi/vm/span.hpp
    psi/vm/containers/allocator.hpp
    psi/vm/containers/b+tree.hpp
    psi/vm/containers/b+tree_print.hpp
    psi/vm/containers/b+tree/base.hpp
    psi/vm/containers/b+tree/impl.hpp
    psi/vm/containers/b+tree/keyed_base.hpp
    psi/vm/containers/vm_vector.hpp
    psi/vm/containers/storage/mmap_threshold.hpp
    psi/vm/containers/storage/vm.hpp
    psi/vm/detail/impl_selection.hpp
    psi/vm/detail/nt.hpp
    psi/vm/detail/posix.hpp
    psi/vm/detail/win32.hpp
    psi/vm/error/error.hpp
    psi/vm/error/error.nt.hpp
    psi/vm/error/error.posix.hpp
    psi/vm/error/error.win32.hpp
    psi/vm/flags/flags.hpp
    psi/vm/flags/flags.posix.hpp
    psi/vm/flags/flags.win32.hpp
    psi/vm/flags/mapping.hpp
    psi/vm/flags/mapping.posix.hpp
    psi/vm/flags/mapping.win32.hpp
    psi/vm/flags/opening.hpp
    psi/vm/flags/opening.posix.hpp
    psi/vm/flags/opening.win32.hpp
    psi/vm/handles/handle.hpp
    psi/vm/handles/handle.posix.hpp
    psi/vm/handles/handle.win32.hpp
    psi/vm/handles/handle_ref.hpp
    psi/vm/mappable_objects/file/file.hpp
    psi/vm/mappable_objects/file/file.posix.hpp
    psi/vm/mappable_objects/file/file.win32.hpp
    psi/vm/mappable_objects/file/handle.hpp
    psi/vm/mappable_objects/file/users.hpp
    psi/vm/mappable_objects/file/utility.hpp
    psi/vm/mappable_objects/shared_memory/flags.hpp
    psi/vm/mappable_objects/shared_memory/mem.hpp
    psi/vm/mappable_objects/shared_memory/policies.hpp
    psi/vm/mappable_objects/shared_memory/android/flags.hpp
    psi/vm/mappable_objects/shared_memory/android/mem.hpp
    psi/vm/mappable_objects/shared_memory/posix/flags.hpp
    psi/vm/mappable_objects/shared_memory/posix/mem.hpp
    psi/vm/mappable_objects/shared_memory/win32/flags.hpp
    psi/vm/mappable_objects/shared_memory/win32/mem.hpp
    psi/vm/mapped_view/flush_manifest.hpp
    psi/vm/mapped_view/guarded_operation.hpp
    psi/vm/mapped_view/mapped_view.hpp
    psi/vm/mapped_view/ops.hpp
    psi/vm/mapped_view/resizable_mapping.hpp
    psi/vm/mapping/mapping.hpp
    psi/vm/mapping/mapping.posix.hpp
    psi/vm/mapping/mapping.win32.hpp
)
get_target_property( sorting_headers    psi_vm_sorting    PSI_VM_HEADERS )
get_target_property( containers_headers psi_vm_containers PSI_VM_HEADERS )
set( listed_headers ${sorting_headers} ${containers_headers} ${vm_only_headers} )
file( GLOB_RECURSE existing_headers CONFIGURE_DEPENDS RELATIVE "${vm_dir}/include" "${vm_dir}/include/*.hpp" )
set( unlisted_headers ${existing_headers} )
list( REMOVE_ITEM unlisted_headers ${listed_headers} )
set( missing_headers ${listed_headers} )
list( REMOVE_ITEM missing_headers ${existing_headers} )
if ( unlisted_headers OR missing_headers )
    message( FATAL_ERROR
        "Headers under include/ that are in no list: ${unlisted_headers}\n"
        "Listed headers that do not exist: ${missing_headers}\n"
        "The lists are in vm.cmake and in ${CMAKE_CURRENT_LIST_FILE}."
    )
endif()

# Compiles each header of the target alone, where only the headers of the target
# and of the targets below it (the further arguments) can be found.
function( psi_vm_check_headers target )
    set( tree "${CMAKE_CURRENT_BINARY_DIR}/${target}_headers" )
    file( REMOVE_RECURSE "${tree}" )
    foreach( owner IN ITEMS ${target} ${ARGN} )
        get_target_property( headers ${owner} PSI_VM_HEADERS )
        foreach( header IN LISTS headers )
            configure_file( "${vm_dir}/include/${header}" "${tree}/${header}" COPYONLY )
        endforeach()
    endforeach()

    # If the library's own include directory can still be found, the check proves
    # nothing.
    file( WRITE "${tree}/only_the_listed_headers.cpp"
        "#if __has_include( <psi/vm/allocation.hpp> )\n#error \"a header of psi::vm can be found\"\n#endif\n" )
    set( sources "${tree}/only_the_listed_headers.cpp" )

    # These adapters need the library of their allocator. For the same reason
    # sort_keys_radix.hpp is compiled here without its radix algorithm: that needs
    # Boost.Range, which these targets do not.
    get_target_property( headers ${target} PSI_VM_HEADERS )
    list( FILTER headers EXCLUDE REGEX "allocators/(dlmalloc|jemalloc|tcmalloc|mimalloc|mi_heap|mi_scoped_heap)\\.hpp$" )
    foreach( header IN LISTS headers )
        string( MAKE_C_IDENTIFIER "${header}" name )
        file( WRITE "${tree}/${name}.cpp" "#include <${header}>\n" )
        list( APPEND sources "${tree}/${name}.cpp" )
    endforeach()

    add_library( ${target}_headers OBJECT ${sources} )
    target_compile_features( ${target}_headers PRIVATE cxx_std_23 )
    set( directories "$<TARGET_PROPERTY:${target},INTERFACE_INCLUDE_DIRECTORIES>" )
    target_include_directories( ${target}_headers PRIVATE "${tree}" "$<LIST:REMOVE_ITEM,${directories},${vm_dir}/include>" )
    target_compile_definitions( ${target}_headers PRIVATE "$<TARGET_PROPERTY:${target},INTERFACE_COMPILE_DEFINITIONS>" )
endfunction()

psi_vm_check_headers( psi_vm_sorting )
psi_vm_check_headers( psi_vm_containers psi_vm_sorting )

# One program for each target, which links nothing else.
foreach( library IN ITEMS sorting containers )
    add_executable( ${library}_only ${library}_only.cpp )
    target_link_libraries( ${library}_only PRIVATE psi::vm_${library} )
    add_test( NAME ${library}_only COMMAND ${library}_only )
endforeach()
