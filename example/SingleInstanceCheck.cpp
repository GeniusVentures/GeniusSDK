/**
 * @file       SingleInstanceCheck.cpp
 * @brief      NW-24 self-check: a second GeniusSDK process on the same data dir must fail Init cleanly.
 * @date       2026-11-27
 */

#include "GeniusSDK.h"

#include <account/GeniusAccount.hpp>
#include <local_secure_storage/impl/MemorySecureStorage.hpp>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace
{
    const char *kTestKey = "deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef";

    bool LoadDevConfig( std::string &out )
    {
        std::ifstream cfg_file( "dev_config.json" );
        if ( !cfg_file.is_open() )
        {
            return false;
        }
        std::stringstream buf;
        buf << cfg_file.rdbuf();
        out = buf.str();
        return !out.empty();
    }
} // namespace

#ifndef _WIN32

int main( int argc, char *argv[] )
{
    // No OS keychain in a check binary: in-memory secure storage.
    sgns::GeniusAccount::SetSecureStorageFactory(
        []( const std::string &identifier ) -> std::shared_ptr<sgns::ISecureStorage>
        { return std::make_shared<sgns::MemorySecureStorage>( identifier ); } );

    // Child mode: try to init on the given dir. Exit 0 = accepted, 2 = rejected.
    if ( argc > 3 && std::string( argv[1] ) == "--try" )
    {
        return GeniusSDKInitWithKey( argv[2], argv[3], kTestKey ) != nullptr ? 0 : 2;
    }

    std::string dev_config;
    if ( !LoadDevConfig( dev_config ) )
    {
        std::cerr << "FAIL: dev_config.json not found next to the binary\n";
        return 1;
    }

    const std::string dir_a = "/tmp/sdk_single_instance_a";
    std::system( ( "rm -rf " + dir_a ).c_str() );

    // 1. First instance initializes fine and holds the data dir.
    const char *first = GeniusSDKInitWithKey( dir_a.c_str(), dev_config.c_str(), kTestKey );
    if ( !first || std::strncmp( first, "Initialized", std::strlen( "Initialized" ) ) != 0 )
    {
        std::cerr << "FAIL: first init did not succeed\n";
        return 1;
    }

    // 2. A second PROCESS on the same data dir must be rejected cleanly (exit 2),
    //    not accepted (exit 0) into silent co-ownership of the databases.
    const auto pid = fork();
    if ( pid == 0 )
    {
        const int rc = execl( argv[0], argv[0], "--try", dir_a.c_str(), dev_config.c_str(), static_cast<char *>( nullptr ) );
        std::cerr << "FAIL: execl rc=" << rc << "\n";
        return 3;
    }
    if ( pid < 0 )
    {
        std::cerr << "FAIL: fork\n";
        return 1;
    }

    int status = 0;
    waitpid( pid, &status, 0 );
    if ( !WIFEXITED( status ) )
    {
        std::cerr << "FAIL: second instance crashed instead of failing cleanly\n";
        return 1;
    }
    if ( WEXITSTATUS( status ) != 2 )
    {
        std::cerr << "FAIL: second instance was accepted (exit " << WEXITSTATUS( status ) << ")\n";
        return 1;
    }

    // 3. Shutdown frees the dir: a fresh init on the same dir works again.
    GeniusSDKShutdown();
    const char *again = GeniusSDKInitWithKey( dir_a.c_str(), dev_config.c_str(), kTestKey );
    if ( !again || std::strncmp( again, "Initialized", std::strlen( "Initialized" ) ) != 0 )
    {
        std::cerr << "FAIL: init after shutdown did not succeed\n";
        return 1;
    }
    GeniusSDKShutdown();

    std::system( ( "rm -rf " + dir_a ).c_str() );
    std::cerr << "PASS: second instance rejected cleanly; shutdown releases the dir\n";
    return 0;
}

#else

int main()
{
    std::cerr << "SKIP: fork-based check is POSIX-only\n";
    return 0;
}

#endif
