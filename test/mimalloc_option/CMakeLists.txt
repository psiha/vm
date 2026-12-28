# A project that includes psi.vm. PSI_VM_MIMALLOC gives it no mimalloc, and
# vm.cmake has to say so when the project sets it (test/CMakeLists.txt looks for
# the warning).
cmake_minimum_required( VERSION 3.27 )
project( psi_vm_mimalloc_option LANGUAGES CXX )

set( PSI_VM_CONTAINERS_ONLY ON )
include( "${CMAKE_CURRENT_SOURCE_DIR}/../../vm.cmake" )
