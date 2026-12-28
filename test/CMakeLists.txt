# psi::vm tests

# Fix ODR violations and compiler and linker option mismatches: add GTest after everything is already setup.
CPMAddPackage( "gh:google/googletest@1.15.2" )

include( GoogleTest )
if ( MSVC AND NOT CLANG_CL )
    target_compile_options( gtest PRIVATE /fp:precise )
elseif ( CLANG_CL )
    # GTest's value printers convert char8_t -> char32_t, which clang-cl flags
    # as -Wcharacter-conversion; with the toolchain's -Werror that fails gtest.
    # /fp:precise alone leaves the complex-arithmetic range clang-cl inherited
    # from the project's global -ffast-math ("basic") in place, which clang
    # then flags (as an error, under -WX) for silently overriding it back to
    # "full" -- so the gcc-style flags need the explicit /clang: passthrough
    # to actually turn fast-math off for this target.
    target_compile_options( gtest PRIVATE
        -Wno-character-conversion
        /clang:-fno-fast-math
        /clang:-fcomplex-arithmetic=full
        /clang:-Wno-error=overriding-option
    )
else()
    target_compile_options( gtest PRIVATE -fno-fast-math )
endif()

# The b+tree benchmark can compare against absl::btree_set - the closest
# shipping container to this one (it also redistributes into a sibling before
# splitting).  Off by default: it pulls in and builds abseil.
option( PSI_VM_BENCH_ABSL "b+tree benchmark: build the absl::btree_set comparison arm" OFF )
if ( PSI_VM_BENCH_ABSL )
    # psi.build's MSVC toolchain defines __GNUC__ globally (clang-cl does
    # support the GNU-style extensions) - abseil reads that as "GNU platform"
    # and tries to build its libsupc++ demangler, which wants cxxabi.h.  Drop
    # it for abseil's subtree only; a subdirectory inherits the directory
    # property as it stands at the add_subdirectory() call.
    get_directory_property( psi_vm_saved_defs COMPILE_DEFINITIONS )
    set( psi_vm_absl_defs ${psi_vm_saved_defs} )
    list( REMOVE_ITEM psi_vm_absl_defs __GNUC__ )
    set_directory_properties( PROPERTIES COMPILE_DEFINITIONS "${psi_vm_absl_defs}" )

    CPMAddPackage(
        NAME               abseil-cpp
        GITHUB_REPOSITORY  abseil/abseil-cpp
        GIT_TAG            20250127.0
        OPTIONS
            "ABSL_PROPAGATE_CXX_STD ON"
            "ABSL_ENABLE_INSTALL OFF"
            "ABSL_BUILD_TESTING OFF"
            "BUILD_TESTING OFF"
    )

    set_directory_properties( PROPERTIES COMPILE_DEFINITIONS "${psi_vm_saved_defs}" )
endif()

set( vm_test_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/allocation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/allocation.win32.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/attributed_span.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/b+tree.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/b+tree_space.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/box.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/containers_fwd.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/cow.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/detail_namespace.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/discard.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/dynamic_bitset.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/strided_view.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/file_allocated_size.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/file_users.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/flat_map.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/flat_set.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/full_disk.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/guarded_operation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/handle_release.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/inplace_merge.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/jagged_array.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/lookup_threshold.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/mmap_threshold.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/ordered_assign.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/page_size.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/populate.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/ranked_bitset.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/reserving_mapped_view.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/refused_growth.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/resizable_mapping.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/small_vector.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/sort.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/strided_vector.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/thin_vector.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vector.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vector_storage.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/vm_vector.cpp"
)

add_executable( vm_unit_tests EXCLUDE_FROM_ALL ${vm_test_sources} )
# It checks what page_size.hpp alone includes, so the precompiled header stays out.
set_source_files_properties( "${CMAKE_CURRENT_SOURCE_DIR}/page_size.cpp" PROPERTIES SKIP_PRECOMPILE_HEADERS ON )
target_link_libraries( vm_unit_tests PRIVATE GTest::gtest_main psi::vm )
# Some tests compare psi.vm's containers with Boost.Container's, or give psi.vm's
# allocators to Boost.Container's containers. Boost.Container's headers include
# headers of Boost.Intrusive and Boost.Move. When the Boost::container target
# exists (with PSI_VM_DLMALLOC, or from a parent project), the tests use it.
# Otherwise only the headers are downloaded, under CPM names of their own: CPM
# adds a name once, so under the usual names a parent project that adds one of
# these libraries after psi.vm would get this download, which has no target.
if ( TARGET Boost::container )
    target_link_libraries( vm_unit_tests PRIVATE Boost::container )
else()
    foreach( library IN ITEMS container intrusive move )
        CPMAddPackage(
            NAME              psi_vm_test_boost_${library}
            GITHUB_REPOSITORY boostorg/${library}
            GIT_TAG           ${boost_ver}
            GIT_SHALLOW       TRUE
            DOWNLOAD_ONLY     YES
        )
        target_include_directories( vm_unit_tests SYSTEM PRIVATE "${psi_vm_test_boost_${library}_SOURCE_DIR}/include" )
    endforeach()
endif()
# The jemalloc and tcmalloc allocators are tested with the installed library.
# jemalloc.hpp calls the functions with the je_ prefix, which jemalloc has only
# when it was configured with --with-jemalloc-prefix=je_ (the macOS default).
foreach( allocator IN ITEMS jemalloc tcmalloc )
    string( TOUPPER ${allocator} ALLOCATOR )
    if ( PSI_VM_${ALLOCATOR} )
        find_library( psi_vm_test_${allocator} ${allocator} REQUIRED )
        target_link_libraries     ( vm_unit_tests PRIVATE "${psi_vm_test_${allocator}}" )
        target_compile_definitions( vm_unit_tests PRIVATE PSI_VM_HAS_${ALLOCATOR}=1 )
    endif()
endforeach()
if ( PSI_VM_MIMALLOC AND TARGET mimalloc-static )
    target_link_libraries     ( vm_unit_tests PRIVATE mimalloc-static )
    target_compile_definitions( vm_unit_tests PRIVATE PSI_VM_HAS_MIMALLOC=1 )
endif()
if ( PSI_VM_BENCH_ABSL )
    target_link_libraries     ( vm_unit_tests PRIVATE absl::btree )
    target_compile_definitions( vm_unit_tests PRIVATE HAVE_ABSL=1 )
    # abseil is not built with this project's warning set
    if ( CLANG_CL OR CMAKE_CXX_COMPILER_ID MATCHES "Clang" )
        target_compile_options( vm_unit_tests PRIVATE -Wno-error )
    endif()
endif()
if ( MSVC AND NOT CLANG_CL )
    target_compile_options( vm_unit_tests PRIVATE /bigobj )
endif()
if ( NOT MSVC OR CLANG_CL ) #:wat: msvc fails to find the pch file in release builds!?
	target_precompile_headers( vm_unit_tests REUSE_FROM psi_vm )
	# It tests that a header needs no other.
	set_source_files_properties( "${CMAKE_CURRENT_SOURCE_DIR}/containers_fwd.cpp" PROPERTIES SKIP_PRECOMPILE_HEADERS ON )
endif()

set_target_properties(
    vm_unit_tests
    PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test"
)

PSI_target_fix_debug_symbols_for_osx_lto( vm_unit_tests )

add_test( "vm_unit_tests" vm_unit_tests )
# GoogleTest succeeds when a filter (GTEST_FILTER) selects no test.
set_tests_properties( vm_unit_tests PROPERTIES FAIL_REGULAR_EXPRESSION "Running 0 tests" )

# A test that needs a program of its own, because it replaces functions of the
# whole program. It is built with vm_unit_tests.
function( vm_add_test_program name source )
    add_executable( ${name} EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/${source}" )
    target_link_libraries( ${name} PRIVATE GTest::gtest_main psi::vm )
    if ( NOT MSVC OR CLANG_CL )
        target_precompile_headers( ${name} REUSE_FROM psi_vm )
    endif()
    set_target_properties( ${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test" )
    PSI_target_fix_debug_symbols_for_osx_lto( ${name} )
    add_dependencies( vm_unit_tests ${name} )
    add_test( ${name} ${name} )
endfunction()

vm_add_test_program( vm_memory_replacement memory_replacement.cpp )

# PSI_VM_MIMALLOC set by a project that includes psi.vm: configure a small one
# with the option on, where the warning has to appear, and off, where it must not.
foreach( value IN ITEMS ON OFF )
    add_test( NAME vm_mimalloc_option_${value}
        COMMAND "${CMAKE_COMMAND}"
            -S "${CMAKE_CURRENT_SOURCE_DIR}/mimalloc_option"
            -B "${CMAKE_CURRENT_BINARY_DIR}/mimalloc_option_${value}"
            -G "${CMAKE_GENERATOR}"
            "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
            -DPSI_VM_MIMALLOC=${value}
    )
endforeach()
set( vm_mimalloc_warning "PSI_VM_MIMALLOC is an[ \r\n]+option" )
set_tests_properties( vm_mimalloc_option_ON  PROPERTIES PASS_REGULAR_EXPRESSION "${vm_mimalloc_warning}" )
set_tests_properties( vm_mimalloc_option_OFF PROPERTIES PASS_REGULAR_EXPRESSION "Generating done" FAIL_REGULAR_EXPRESSION "${vm_mimalloc_warning}" )

# A program that defines only some of the functions of allocators/memory.hpp must
# not link. The test builds it and requires that the build fails with the
# linker's message about them.
# Apple's linker links such a program when it strips dead code, which only a
# Debug build does not ask it to.
if ( NOT APPLE OR CMAKE_BUILD_TYPE STREQUAL "Debug" )
    add_executable( vm_memory_replaced_in_part EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/memory_replaced_in_part.cpp" )
    target_link_libraries( vm_memory_replaced_in_part PRIVATE psi::vm )
    if ( NOT MSVC OR CLANG_CL )
        target_precompile_headers( vm_memory_replaced_in_part REUSE_FROM psi_vm )
    endif()
    add_test( NAME vm_memory_replaced_in_part COMMAND "${CMAKE_COMMAND}"
        "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
        -DCONFIG=$<CONFIG>
        -DTARGET=vm_memory_replaced_in_part
        -P "${CMAKE_CURRENT_SOURCE_DIR}/expect_link_failure.cmake"
    )
endif()

if ( NOT WIN32 ) # the CRT of Windows has a realloc for aligned blocks
    vm_add_test_program( vm_aligned_memory_runs_out aligned_memory_runs_out.cpp )
endif()

# The lifetime annotations of attributed_span, sorted_range and sorted_view: a
# compile, not a test to run - clang's -verify fails it when a line that
# dangles does not draw the warning it is annotated with, or any other line
# draws one.
if ( CMAKE_CXX_COMPILER_ID MATCHES "Clang" )
    add_library( attributed_span_dangling OBJECT EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/attributed_span_dangling.cpp" )
    target_link_libraries( attributed_span_dangling PRIVATE psi::vm )
    target_compile_options( attributed_span_dangling PRIVATE -Wno-error -Xclang -verify )
    set_target_properties( attributed_span_dangling PROPERTIES DISABLE_PRECOMPILE_HEADERS ON )
    add_dependencies( vm_unit_tests attributed_span_dangling )
endif()

# Codegen comparison for small_vector layouts (not a test — for disassembly inspection)
add_library( small_vector_codegen OBJECT EXCLUDE_FROM_ALL
    "${CMAKE_CURRENT_SOURCE_DIR}/small_vector_codegen.cpp"
)
target_link_libraries( small_vector_codegen PRIVATE psi::vm )
if ( NOT MSVC OR CLANG_CL )
    target_precompile_headers( small_vector_codegen REUSE_FROM psi_vm )
endif()

# Module correctness smoke test (module.cmake, PSI_VM_MODULE) — only built when the option is on,
# so it adds nothing to the default (off) CI matrix.
if ( PSI_VM_MODULE AND TARGET psi_vm_module )
    add_executable( vm_module_smoke_test EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/module_smoke_test.cpp" )
    # psi_vm_module supplies the declarations (import psi.vm;); psi::vm supplies the real
    # out-of-line definitions those declarations point at (allocation.cpp, the throw_* helpers, ...).
    target_link_libraries( vm_module_smoke_test PRIVATE psi_vm_module psi::vm )
    set_target_properties( vm_module_smoke_test PROPERTIES CXX_SCAN_FOR_MODULES ON DISABLE_PRECOMPILE_HEADERS ON )
    add_test( "vm_module_smoke_test" vm_module_smoke_test )
endif()

# Per-subsystem module correctness smoke test: a consumer combining several of the submodules
# module.cmake generates (containers, mapping, mapped_view, file, shared_memory, containers.vm_backed)
# links without conflict even though none of them `import` one another.
if ( PSI_VM_MODULE AND TARGET psi_vm_module_containers )
    add_executable( vm_submodule_smoke_test EXCLUDE_FROM_ALL "${CMAKE_CURRENT_SOURCE_DIR}/submodule_smoke_test.cpp" )
    target_link_libraries( vm_submodule_smoke_test PRIVATE
        psi_vm_module_containers
        psi_vm_module_mapping
        psi_vm_module_mapped_view
        psi_vm_module_file
        psi_vm_module_shared_memory
        psi_vm_module_containers_vm_backed
        psi::vm
    )
    set_target_properties( vm_submodule_smoke_test PROPERTIES CXX_SCAN_FOR_MODULES ON DISABLE_PRECOMPILE_HEADERS ON )
    add_test( "vm_submodule_smoke_test" vm_submodule_smoke_test )
endif()
