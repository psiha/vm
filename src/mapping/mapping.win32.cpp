////////////////////////////////////////////////////////////////////////////////
///
/// Copyright (c) Domagoj Saric 2010 - 2026.
///
/// Use, modification and distribution is subject to the
/// Boost Software License, Version 1.0.
/// (See accompanying file LICENSE_1_0.txt or copy at
/// http://www.boost.org/LICENSE_1_0.txt)
///
/// For more information, see http://www.boost.org
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include <psi/vm/mapping/mapping.hpp>
#include <psi/vm/mappable_objects/file/file.win32.hpp>

//#include <boost/winapi/system.hpp> //...broken?
#include <psi/vm/detail/nt.hpp>
#include <psi/vm/detail/win32.hpp>

#include <psi/build/attributes.hpp>

#include <boost/assert.hpp>

#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------
inline namespace win32
{
//------------------------------------------------------------------------------
PSI_COLD [[ gnu::noinline ]]
std::uint64_t get_size( mapping::const_handle const mapping_handle ) noexcept
{
    using namespace nt;
    SECTION_BASIC_INFORMATION info;
    info.SectionSize.QuadPart = 0; // simplify user code: return zero for closed/default constructed handles
    auto const result{ NtQuerySection( mapping_handle.value, SECTION_INFORMATION_CLASS::SectionBasicInformation, &info, sizeof( info ), nullptr ) };
    BOOST_ASSUME( result == STATUS_SUCCESS || !mapping_handle );
    return info.SectionSize.QuadPart;
}

namespace impl::create_mapping_impl
{
    HANDLE map_file( file_handle::reference file, flags::mapping::access_rights::object, flags::flags_t, std::uint64_t size ) noexcept;
    extern std::size_t const max_anonymous_pf_mapping_size;
}

namespace
{
    // The last Win32 error as an NTSTATUS (what NTSTATUS_FROM_WIN32 makes):
    // RtlNtStatusToDosError() gives it back.
    nt::error last_error_status() noexcept { return static_cast<nt::error>( 0xC007'0000 | ( err::last_win32_error::get() & 0xFFFF ) ); }
} // anonymous namespace

err::fallible_result<void, nt::error> set_size( mapping & the_mapping, std::uint64_t const new_size ) noexcept
{
    using namespace nt;

    if ( the_mapping.is_file_based() )
    {
        win32::handle & mapping_handle{ the_mapping };
        auto const make_section
        {
            [ & ]( std::uint64_t const size ) noexcept
            {
                mapping_handle.reset( impl::create_mapping_impl::map_file( the_mapping.underlying_file(), the_mapping.ap, the_mapping.view_mapping_flags.page_protection, size ) );
                return static_cast<bool>( the_mapping );
            }
        };
        // Without a section the file is an empty one, or one whose section could
        // not be made again below.
        auto const current_size{ the_mapping ? get_size( the_mapping ) : get_size( the_mapping.underlying_file() ) };
        if ( current_size <= new_size ) [[ likely ]]
        {
            if ( the_mapping )
            {
                LARGE_INTEGER ntsz{ .QuadPart = static_cast<LONGLONG>( new_size ) };
                auto const result{ NtExtendSection( the_mapping.get(), &ntsz ) };
                if ( !NT_SUCCESS( result ) ) [[ unlikely ]]
                    return result;
                BOOST_ASSERT( ntsz.QuadPart >= static_cast<LONGLONG>( new_size ) );
            }
            else
            if ( new_size && !make_section( new_size ) ) [[ unlikely ]] // (which extends the file)
                return last_error_status();
        }
        else
        {
            // NtExtendSection does not support downsizing: it can report success
            // for a size below the present one and change that of the section
            // only, not that of the file.
            auto const underlying_file{ the_mapping.underlying_file() };
            mapping_handle.close(); // the file cannot get shorter while a section of it is open
            auto const file_resize_result{ set_size( underlying_file, new_size )() };
            // Windows refuses to make a file shorter while any process still
            // maps a view of it (ERROR_USER_MAPPED_FILE), and a view outlives
            // the handles it was made through. The section is then made again
            // at the length the file kept, so the mapping stays usable.
            auto const resized     { file_resize_result.succeeded() };
            auto const section_size{ resized ? new_size : current_size };
            if ( section_size && !make_section( section_size ) ) [[ unlikely ]]
                return last_error_status();
            if ( !resized ) [[ unlikely ]]
                return nt::error/*...mrmlj...*/( 0xC007'0000 | file_resize_result.error().value ); // TODO fully move to NativeNT API https://cpp.hotexamples.com/examples/-/-/NtSetInformationFile/cpp-ntsetinformationfile-function-examples.html
        }
    }
    else
    {
        BOOST_ASSERT( get_size( the_mapping ) == impl::create_mapping_impl::max_anonymous_pf_mapping_size );
        if ( new_size > impl::create_mapping_impl::max_anonymous_pf_mapping_size ) [[ unlikely ]]
            return nt::STATUS_SECTION_NOT_EXTENDED;
    }
    return err::success;
}

//------------------------------------------------------------------------------
} // namespace win32
//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
