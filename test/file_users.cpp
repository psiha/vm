// Users of a file another process owns (mappable_objects/file/users.hpp): a
// registration is seen by the owner, keeps opted-in storage from shortening
// its file, and ends when the registered open file closes, also when the
// process that holds it is killed.
#include <psi/vm/containers/vm_vector.hpp>

#if PSI_VM_FILE_USERS // built only with the PSI_VM_FILE_USERS option
#include <psi/vm/mappable_objects/file/file.hpp>
#include <psi/vm/mappable_objects/file/users.hpp>
#include <psi/vm/mappable_objects/file/utility.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>

#ifdef _WIN32
#   include <windows.h>
#else
#   include <fcntl.h>
#   include <signal.h>
#   include <sys/mman.h>
#   include <sys/wait.h>
#   include <unistd.h>
#endif
//------------------------------------------------------------------------------
namespace psi::vm
{
//------------------------------------------------------------------------------

namespace
{
    std::size_t file_length( char const * const path ) { return static_cast<std::size_t>( std::filesystem::file_size( path ) ); }

    file_handle open_for_reading( char const * const path ) { return create_file( path, create_r_file_flags() ); }

    // Lock release after a process dies is asynchronous on some systems.
    bool eventually( auto const condition )
    {
        auto const deadline{ std::chrono::steady_clock::now() + std::chrono::seconds{ 10 } };
        while ( !condition() )
        {
            if ( std::chrono::steady_clock::now() > deadline )
                return false;
            std::this_thread::sleep_for( std::chrono::milliseconds{ 5 } );
        }
        return true;
    }

    struct scoped_file
    {
        explicit scoped_file( char const * const name ) : path{ name } { remove(); }
        ~scoped_file() { remove(); }
        void remove() const { std::error_code ec; std::filesystem::remove( path, ec ); }
        char const * path;
    };

    using test_vector = vm_vector<std::uint32_t, std::uint32_t>;

    void fill( test_vector & vec, char const * const path, bool const keep_length )
    {
        vec.map_file( path, flags::named_object_construction_policy::create_new_or_truncate_existing );
        vec.keep_file_length_for_users( keep_length );
        for ( std::uint32_t i{ 0 }; i < 40'000; ++i )
            vec.emplace_back( i );
    }

    // A process that holds a registration of its own open of the file until
    // it is killed. Windows: this test binary started again, running only
    // file_users.DISABLED_user_process.
    class user_process
    {
    public:
        explicit user_process( char const * const path )
        {
#       ifdef _WIN32
            std::string const ready{ std::string{ path } + ".ready" };
            std::filesystem::remove( ready );
            wchar_t self[ MAX_PATH ];
            ::GetModuleFileNameW( nullptr, self, MAX_PATH );
            std::wstring command_line{ L"\"" };
            command_line += self;
            command_line += L"\" --gtest_also_run_disabled_tests --gtest_filter=file_users.DISABLED_user_process";
            ::SetEnvironmentVariableA( "PSI_VM_FILE_USER_PATH", path );
            STARTUPINFOW startup{ .cb = sizeof( STARTUPINFOW ) };
            PROCESS_INFORMATION info{};
            auto const started{ ::CreateProcessW( nullptr, command_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &info ) };
            ::SetEnvironmentVariableA( "PSI_VM_FILE_USER_PATH", nullptr );
            if ( !started )
                return;
            ::CloseHandle( info.hThread );
            process_ = info.hProcess;
            ready_ = eventually( [ & ]{ return std::filesystem::exists( ready ); } );
            std::filesystem::remove( ready );
#       else
            int pipe_ends[ 2 ];
            if ( ::pipe( pipe_ends ) != 0 )
                return;
            pid_ = ::fork();
            if ( pid_ == 0 )
            {
                // Only async signal safe calls past this point.
                auto const fd{ ::open( path, O_RDONLY | O_CLOEXEC ) };
                if ( ( fd >= 0 ) && register_file_user( file_handle::reference{ fd } )().succeeded() )
                    while ( ::write( pipe_ends[ 1 ], "r", 1 ) != 1 ) {}
                for ( ;; )
                    ::pause();
            }
            ::close( pipe_ends[ 1 ] );
            char byte;
            ready_ = ( pid_ > 0 ) && ( ::read( pipe_ends[ 0 ], &byte, 1 ) == 1 );
            ::close( pipe_ends[ 0 ] );
#       endif
        }

        bool ready() const noexcept { return ready_; }

        void kill()
        {
#       ifdef _WIN32
            if ( process_ )
            {
                ::TerminateProcess( process_, 9 );
                ::WaitForSingleObject( process_, INFINITE );
                ::CloseHandle( process_ );
                process_ = nullptr;
            }
#       else
            if ( pid_ > 0 )
            {
                ::kill( pid_, SIGKILL );
                int status;
                ::waitpid( pid_, &status, 0 );
                pid_ = 0;
            }
#       endif
        }

        ~user_process() { kill(); }

    private:
#   ifdef _WIN32
        HANDLE process_{ nullptr };
#   else
        pid_t  pid_    { 0 };
#   endif
        bool   ready_  { false };
    };
} // anonymous namespace


TEST( file_users, a_registration_is_seen_by_the_owner_until_it_ends_or_its_file_closes )
{
    scoped_file const file{ "test_file_users.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );
    EXPECT_FALSE( file_has_users( owner ) );

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    EXPECT_TRUE ( file_has_users    ( owner ) );
    EXPECT_FALSE( exclude_file_users( owner ) );

    unregister_file_user( reader );
    EXPECT_FALSE( file_has_users( owner ) );
    ASSERT_TRUE ( exclude_file_users( owner ) ) << "no users: the owner gets the exclusive lock";
    readmit_file_users( owner );

    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    EXPECT_TRUE( file_has_users( owner ) );
    reader.close();
    EXPECT_FALSE( file_has_users( owner ) ) << "closing the registered file ends the registration";
}


// An open file is registered or it is not, on every system: registering it
// again changes nothing, and one unregister ends the registration.
TEST( file_users, registering_an_open_file_twice_is_one_registration )
{
    scoped_file const file{ "test_file_users_twice.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    unregister_file_user( reader );
    EXPECT_FALSE( file_has_users( owner ) );
    ASSERT_TRUE ( exclude_file_users( owner ) );
    readmit_file_users( owner );
}


// Asking whether a file has users, also through the registered open file
// itself, leaves the registration in place.
TEST( file_users, asking_whether_the_file_has_users_keeps_a_registration )
{
    scoped_file const file{ "test_file_users_ask.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    static_cast<void>( file_has_users( reader ) );
    EXPECT_TRUE ( file_has_users    ( owner ) );
    EXPECT_FALSE( exclude_file_users( owner ) );
}


// A reader that registers while the owner holds the exclusive lock waits for
// the owner to let go, and then holds a registration.
TEST( file_users, a_reader_waits_while_the_owner_shrinks )
{
    scoped_file const file{ "test_file_users_wait.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );
    ASSERT_TRUE( exclude_file_users( owner ) );

    auto reader{ open_for_reading( file.path ) };
    std::atomic<bool> started   { false };
    std::atomic<bool> registered{ false };
    std::thread waiter{ [ &reader, &started, &registered ]{ started = true; registered = register_file_user( reader )().succeeded(); } };
    ASSERT_TRUE( eventually( [ & ]{ return started.load(); } ) );
    std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } );
    EXPECT_FALSE( registered ) << "the reader registered while the owner held the exclusive lock";

    readmit_file_users( owner );
    waiter.join();
    EXPECT_TRUE( registered );
    EXPECT_TRUE( file_has_users( owner ) );
}

// A registration with a deadline gives up while the owner holds the exclusive
// lock past it, and gets the registration when the owner lets go before it.
TEST( file_users, a_registration_with_a_deadline_waits_only_until_the_deadline )
{
    using namespace std::chrono_literals;
    using enum file_user_registration_result;
    scoped_file const file{ "test_file_users_deadline.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );
    ASSERT_TRUE( exclude_file_users( owner ) );

    auto reader{ open_for_reading( file.path ) };
    EXPECT_EQ( try_register_file_user( reader ), excluded );
    auto const start{ std::chrono::steady_clock::now() };
    EXPECT_EQ( try_register_file_user( reader, start + 50ms ), excluded );
    EXPECT_GE( std::chrono::steady_clock::now() - start, 50ms );

    std::thread owner_lets_go{ [ &owner ]{ std::this_thread::sleep_for( 50ms ); readmit_file_users( owner ); } };
    EXPECT_EQ( try_register_file_user( reader, std::chrono::steady_clock::now() + 10s ), registered );
    owner_lets_go.join();
    EXPECT_TRUE( file_has_users( owner ) );
}


// A registration guard ends the registration with its scope; a released one
// lasts until its open file is closed.
TEST( file_users, a_registration_guard_ends_the_registration_with_its_scope )
{
    scoped_file const file{ "test_file_users_guard.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );

    auto reader{ open_for_reading( file.path ) };
    {
        ASSERT_EQ( try_register_file_user( reader ), file_user_registration_result::registered );
        file_user_registration registration{ reader };
        EXPECT_TRUE( file_has_users( owner ) );
        auto moved{ std::move( registration ) };
        EXPECT_FALSE( registration );
        EXPECT_TRUE ( file_has_users( owner ) );
    }
    EXPECT_FALSE( file_has_users( owner ) );

    {
        ASSERT_TRUE( register_file_user( reader )().succeeded() );
        file_user_registration registration{ reader };
        registration.release();
    }
    EXPECT_TRUE( file_has_users( owner ) );
    reader.close();
    EXPECT_FALSE( file_has_users( owner ) );
}

#ifdef _WIN32
// A registration of a file opened for overlapped I/O that has to wait ends
// only when it gets the lock, not when other I/O on the same handle completes.
TEST( file_users, a_waiting_registration_of_an_overlapped_handle_ignores_other_io )
{
    scoped_file const file{ "test_file_users_overlapped.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );
    ASSERT_TRUE( exclude_file_users( owner ) );

    auto const reader{ ::CreateFileA( file.path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr ) };
    ASSERT_NE( reader, INVALID_HANDLE_VALUE );
    std::atomic<bool> started   { false };
    std::atomic<int>  registered{ -1 };
    std::thread waiter{ [ reader, &started, &registered ]{ started = true; registered = register_file_user( file_handle::reference{ reader } )().succeeded(); } };
    ASSERT_TRUE( eventually( [ & ]{ return started.load(); } ) );
    std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } );

    // A read without an event of its own: its completion signals the handle.
    char       bytes[ 16 ];
    OVERLAPPED read{};
    DWORD      read_size;
    if ( !::ReadFile( reader, bytes, sizeof( bytes ), nullptr, &read ) )
        ASSERT_EQ( ::GetLastError(), static_cast<DWORD>( ERROR_IO_PENDING ) );
    ASSERT_TRUE( ::GetOverlappedResult( reader, &read, &read_size, TRUE ) );
    std::this_thread::sleep_for( std::chrono::milliseconds{ 100 } );
    EXPECT_EQ( registered, -1 ) << "the registration ended before it got the lock";

    readmit_file_users( owner );
    waiter.join();
    EXPECT_EQ( registered, 1 );
    EXPECT_TRUE( file_has_users( owner ) );
    ::CloseHandle( reader );
}
#endif


// Opted-in storage leaves its file as long as it is while the file has a user,
// and the contents read back; once the user is gone shrink_to_fit() hands the
// slack back.
TEST( file_users, opted_in_storage_keeps_its_file_length_while_the_file_has_users )
{
    scoped_file const file{ "test_file_users_kept.vec" };
    test_vector vec;
    fill( vec, file.path, true );
    EXPECT_TRUE( vec.keeps_file_length_for_users() );
    auto const grown_length{ file_length( file.path ) };

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    vec.resize( 1'000 );
    vec.shrink_to_fit();
    EXPECT_EQ( file_length( file.path ), grown_length );
    for ( std::uint32_t i{ 0 }; i < 1'000; ++i )
        ASSERT_EQ( vec[ i ], i );

    reader.close();
    vec.shrink_to_fit();
    EXPECT_LT( file_length( file.path ), grown_length );
    for ( std::uint32_t i{ 0 }; i < 1'000; ++i )
        ASSERT_EQ( vec[ i ], i );
}


// Storage that did not ask for it pays nothing and shrinks its file as before,
// users or not.
TEST( file_users, storage_that_did_not_opt_in_shrinks_its_file_as_before )
{
    scoped_file const file{ "test_file_users_plain.vec" };
    test_vector vec;
    fill( vec, file.path, false );
    auto const grown_length{ file_length( file.path ) };

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    vec.resize( 1'000 );
    vec.shrink_to_fit();
    EXPECT_LT( file_length( file.path ), grown_length );
}


// A user that is killed does not keep the file long: the system releases its
// registration with the process.
TEST( file_users, a_killed_user_does_not_keep_the_file_long )
{
    scoped_file const file{ "test_file_users_killed.vec" };
    test_vector vec;
    fill( vec, file.path, true );
    auto const grown_length{ file_length( file.path ) };

    user_process user{ file.path };
    ASSERT_TRUE( user.ready() );
    EXPECT_TRUE( file_has_users( vec.underlying_file() ) );
    vec.resize( 1'000 );
    vec.shrink_to_fit();
    EXPECT_EQ( file_length( file.path ), grown_length ) << "a live user in another process";

    user.kill();
    ASSERT_TRUE( eventually( [ & ]{ return !file_has_users( vec.underlying_file() ); } ) );
    vec.shrink_to_fit();
    EXPECT_LT( file_length( file.path ), grown_length );
    for ( std::uint32_t i{ 0 }; i < 1'000; ++i )
        ASSERT_EQ( vec[ i ], i );
}

#ifdef _WIN32
// The other process of a_killed_user_does_not_keep_the_file_long (started by
// it, never run otherwise).
TEST( file_users, DISABLED_user_process )
{
    auto const path{ std::getenv( "PSI_VM_FILE_USER_PATH" ) };
    if ( !path )
        GTEST_SKIP();
    auto reader{ open_for_reading( path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    auto ready{ create_file( ( std::string{ path } + ".ready" ).c_str(), create_rw_file_flags() ) };
    ready.close();
    ::Sleep( INFINITE );
}
#else
// The owner registers an open of its own and hands it to a reader (a
// descriptor passed over a UNIX socket, here inherited): once the owner closes
// its copy the registration is the reader's alone and ends when the reader
// dies.
TEST( file_users, a_registration_handed_to_another_process_ends_with_that_process )
{
    scoped_file const file{ "test_file_users_handed.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );

    auto handed{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( handed )().succeeded() );
    auto const pid{ ::fork() };
    ASSERT_GE( pid, 0 );
    if ( pid == 0 )
        for ( ;; )
            ::pause();
    handed.close();
    EXPECT_TRUE( file_has_users( owner ) ) << "the other process still holds the open file";

    ::kill( pid, SIGKILL );
    int status;
    ::waitpid( pid, &status, 0 );
    EXPECT_TRUE( eventually( [ & ]{ return !file_has_users( owner ); } ) );
}
#endif

#ifdef __linux__
// Linux: a mapping made through the registered open file keeps the
// registration after the descriptor is closed, until the mapping goes.
TEST( file_users, a_mapping_keeps_the_registration_after_its_descriptor_closes )
{
    scoped_file const file{ "test_file_users_mapped.bin" };
    auto owner{ create_file( file.path, create_rw_file_flags( flags::named_object_construction_policy::create_new_or_truncate_existing ) ) };
    ASSERT_TRUE( set_size( owner, 4096 )().succeeded() );

    auto reader{ open_for_reading( file.path ) };
    ASSERT_TRUE( register_file_user( reader )().succeeded() );
    auto * const view{ ::mmap( nullptr, 4096, PROT_READ, MAP_SHARED, reader.get(), 0 ) };
    ASSERT_NE( view, MAP_FAILED );
    reader.close();
    EXPECT_TRUE( file_has_users( owner ) );
    ::munmap( view, 4096 );
    EXPECT_FALSE( file_has_users( owner ) );
}
#endif

//------------------------------------------------------------------------------
} // namespace psi::vm
//------------------------------------------------------------------------------
#endif // PSI_VM_FILE_USERS
