/**
 * @file       GeniusSDK.cpp
 * @brief
 * @date       2024-05-26
 * @author     Henrique A. Klein (hklein@gnus.ai)
 */

#include "GeniusSDK.h"
#include "make_genius_address.hpp"

#include "GeniusSDK.hpp"

#include <account/GeniusAccount.hpp>
#include <algorithm>
#include <blockchain/Blockchain.hpp>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <spdlog/spdlog.h>
#include <string>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "account/GeniusNode.hpp"

#include <boost/algorithm/hex.hpp>
#include <boost/exception/all.hpp>
#include <boost/interprocess/sync/file_lock.hpp>
#include <boost/multiprecision/cpp_int/import_export.hpp>
#include <boost/outcome.hpp>
#include <rapidjson/document.h>
#include <rapidjson/filereadstream.h>
#include <rapidjson/filewritestream.h>
#include <rapidjson/writer.h>

#include <base/buffer.hpp>
#include <processing/processing_service.hpp>
#include <processing/proto/SGProcessing.pb.h>

namespace
{

    class JsonError : public boost::exception
    {
    public:
        explicit JsonError( std::string msg ) : message( std::move( msg ) ) {}

        const char *what() const noexcept
        {
            return message.c_str();
        }

    private:
        std::string message;
    };

    outcome::result<sgns::TokenID, JsonError> ParseTokenID( const rapidjson::Value &v )
    {
        if ( !v.IsString() )
        {
            return outcome::failure( JsonError( "Invalid TokenID field: expected hex string" ) );
        }

        std::string s = v.GetString();
        std::string hex;

        if ( s.size() >= 2 && ( s.rfind( "0x", 0 ) == 0 || s.rfind( "0X", 0 ) == 0 ) )
        {
            hex = s.substr( 2 );
        }
        else
        {
            hex = s;
        }

        if ( hex.size() != 64 )
        {
            return outcome::failure( JsonError( "Invalid TokenID: must be exactly 64 hex digits" ) );
        }

        std::array<uint8_t, 32> buf;
        try
        {
            boost::algorithm::unhex( hex.begin(), hex.end(), buf.begin() );
        }
        catch ( ... )
        {
            return outcome::failure( JsonError( "TokenID contains invalid hex digits" ) );
        }

        return outcome::success( sgns::TokenID::FromBytes( buf.data(), buf.size() ) );
    }

    // Helper function to parse JSON string into GeniusNodeConfig
    outcome::result<GeniusNodeConfig, JsonError> ParseDevConfig( const std::string &jsonStr, const std::string &base_path )
    {
        GeniusNodeConfig       config_from_file = {};
        rapidjson::Document    document;
        rapidjson::ParseResult parseResult = document.Parse( jsonStr.c_str() );
        if ( parseResult == nullptr )
        {
            return outcome::failure( JsonError( "Parse error" ) );
        }

        if ( !document.HasMember( "Address" ) || !document["Address"].IsString() )
        {
            return outcome::failure( JsonError( "Missing or invalid 'Address'" ) );
        }
        // JSON key stays "Cut" for compatibility with shipped dev_config.json
        // files (GeniusWallet assets, SDK example). SuperGenius renamed the
        // struct member DevCut -> DevFraction (std::string, decimal form
        // "0.35" = 35%), so the value must be a string.
        if ( !document.HasMember( "Cut" ) || !document["Cut"].IsString() )
        {
            return outcome::failure( JsonError( "Missing or invalid 'Cut'" ) );
        }
        if ( !document.HasMember( "TokenValue" ) || !document["TokenValue"].IsString() )
        {
            return outcome::failure( JsonError( "Missing or invalid 'TokenValue'" ) );
        }
        if ( !document.HasMember( "TokenID" ) || !document["TokenID"].IsString() )
        {
            return outcome::failure( JsonError( "Missing or invalid 'TokenID'" ) );
        }
        auto tidRes = ParseTokenID( document["TokenID"] );
        if ( !tidRes )
        {
            return outcome::failure( JsonError( std::string( "Failed to parse TokenID: " ) + tidRes.error().what() ) );
        }

        config_from_file.Addr = std::string( document["Address"].GetString(), document["Address"].GetStringLength() );
        config_from_file.DevFraction = document["Cut"].GetString();
        config_from_file.TokenValueInGNUS = document["TokenValue"].GetString();
        config_from_file.TokenID          = tidRes.value();
        // Downstream paths concatenate base_path + "name" without a separator
        // (node data dir, crdt_config); without the slash those land OUTSIDE
        // base_path as glued sibling names.
        if ( !base_path.empty() && base_path.back() != '/' && base_path.back() != '\\' )
        {
            config_from_file.BaseWritePath = base_path + "/";
        }
        else
        {
            config_from_file.BaseWritePath = base_path;
        }

        return outcome::success( config_from_file );
    }

    GeniusMatrix matrix_from_vector_of_vector( const std::vector<std::vector<uint8_t>> &vec )
    {
        uint64_t size = vec.size();

        GeniusMatrix matrix = { size, reinterpret_cast<GeniusArray *>( malloc( size * sizeof( GeniusArray ) ) ) };

        for ( uint64_t i = 0; i < size; i++ )
        {
            matrix.ptr[i] = GeniusArray{ vec[i].size(),
                                         reinterpret_cast<uint8_t *>( malloc( vec[i].size() * sizeof( uint8_t ) ) ) };
            memcpy( matrix.ptr[i].ptr, vec[i].data(), vec[i].size() * sizeof( uint8_t ) );
        }

        return matrix;
    }

    GeniusMatrix matrix_from_buffer( const std::vector<sgns::base::Buffer> &vec )
    {
        uint64_t size = vec.size();

        GeniusMatrix matrix = { size, reinterpret_cast<GeniusArray *>( malloc( size * sizeof( GeniusArray ) ) ) };

        for ( uint64_t i = 0; i < size; i++ )
        {
            matrix.ptr[i] = GeniusArray{ vec[i].size(),
                                         reinterpret_cast<uint8_t *>( malloc( vec[i].size() * sizeof( uint8_t ) ) ) };
            memcpy( matrix.ptr[i].ptr, vec[i].data(), vec[i].size() * sizeof( uint8_t ) );
        }

        return matrix;
    }

    SGTransaction::RegistrationMetadata ToRegistrationMetadataProto( const GeniusRegistrationMetadata &metadata )
    {
        SGTransaction::RegistrationMetadata proto_metadata;

        proto_metadata.set_game_id(
            std::string( metadata.game_id, strnlen( metadata.game_id, sizeof( metadata.game_id ) ) ) );
        proto_metadata.set_publisher_id(
            std::string( metadata.publisher_id, strnlen( metadata.publisher_id, sizeof( metadata.publisher_id ) ) ) );
        proto_metadata.set_dev_wallet(
            std::string( metadata.dev_wallet, strnlen( metadata.dev_wallet, sizeof( metadata.dev_wallet ) ) ) );
        proto_metadata.set_peers_cut( metadata.peers_cut );

        return proto_metadata;
    }

    GeniusRegistrationMetadata FromRegistrationMetadataProto( const SGTransaction::RegistrationMetadata &proto )
    {
        GeniusRegistrationMetadata metadata = {};

        std::strncpy( metadata.game_id, proto.game_id().c_str(), sizeof( metadata.game_id ) - 1 );
        metadata.game_id[sizeof( metadata.game_id ) - 1] = '\0';

        std::strncpy( metadata.publisher_id, proto.publisher_id().c_str(), sizeof( metadata.publisher_id ) - 1 );
        metadata.publisher_id[sizeof( metadata.publisher_id ) - 1] = '\0';

        std::strncpy( metadata.dev_wallet, proto.dev_wallet().c_str(), sizeof( metadata.dev_wallet ) - 1 );
        metadata.dev_wallet[sizeof( metadata.dev_wallet ) - 1] = '\0';

        metadata.peers_cut = proto.peers_cut();

        return metadata;
    }

    // FFI char* inputs point into fixed-size caller buffers that may lack a
    // NUL; bound every read to the declared capacity so a malformed input
    // cannot scan past the allocation.
    std::string BoundedString( const char *src, size_t capacity )
    {
        if ( src == nullptr )
        {
            return {};
        }
        return std::string( src, strnlen( src, capacity ) );
    }

    // Job JSON is not a fixed-capacity field: every real caller passes a
    // NUL-terminated string sized to the whole job (the wallet accepts jobs
    // up to 5 MB), so JsonData_t's declared 2048 is not its capacity.
    // Bounding the job read there cut every job longer than 2048 bytes in
    // half and GetCost/Process answered 0 with no error. This bound only
    // stops an unbounded scan over garbage; callers must NUL-terminate.
    constexpr size_t jobJsonMaxBytes = 5 * 1024 * 1024;

    std::string BoundedJobJson( const char *src )
    {
        return BoundedString( src, jobJsonMaxBytes );
    }

    using sdk_detail::MakeGeniusAddress;

    std::shared_ptr<sgns::GeniusNode> GeniusNodeInstance;
    // ponytail: serialize SDK calls with one lock; if this becomes a bottleneck, split node lifetime from read/write API locks.
    std::recursive_mutex GeniusSDKMutex;

    // ponytail: single-instance guard, one data dir per process (the desktop
    // double-launch case). boost::interprocess::file_lock is fcntl-based on
    // POSIX (per-process), LockFile on Windows; both stop a second process,
    // neither stops a re-Init in the same process - that just replaces the node.
    std::unique_ptr<boost::interprocess::file_lock> InstanceLock;

    bool AcquireInstanceLock( const char *base_path )
    {
        namespace bip = boost::interprocess;
        try
        {
            const auto lock_path = std::filesystem::path( base_path ) / ".genius_sdk_instance.lock";
            std::filesystem::create_directories( lock_path.parent_path() );
            std::ofstream( lock_path, std::ios::app ); // file_lock needs an existing file
            auto lock = std::make_unique<bip::file_lock>( lock_path.string().c_str() );
            if ( !lock->try_lock() )
            {
                SPDLOG_ERROR( "another GeniusSDK instance is already running on {}", lock_path.string() );
                return false;
            }
            if ( InstanceLock )
            {
                InstanceLock->unlock(); // a previous Init in this process: switch dirs
            }
            InstanceLock = std::move( lock );
            return true;
        }
        catch ( const std::exception &e )
        {
            SPDLOG_ERROR( "instance lock error: {}", e.what() );
            return false;
        }
    }

    void ReleaseInstanceLock()
    {
        if ( InstanceLock )
        {
            try
            {
                InstanceLock->unlock();
            }
            catch ( ... )
            {
            }
            InstanceLock.reset();
        }
    }

    const char *MakeInitReturnValue( const char *base_path )
    {
        thread_local std::string ret_val;
        ret_val.assign( "Initialized on " );
        ret_val.append( base_path );
        return ret_val.c_str();
    }
}

std::shared_ptr<sgns::GeniusNode> GeniusSDKGetNode()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );
    return GeniusNodeInstance; // shared_ptr copy — safe handoff
}

const char *GeniusSDKInit( const char *base_path, const char *dev_config )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !base_path || !dev_config || dev_config[0] == '\0' )
    {
        SPDLOG_ERROR( "base_path and dev_config must not be empty!" );
        return nullptr;
    }
    auto cfg = ParseDevConfig( BoundedString( dev_config, sizeof( JsonData_t ) ),
                                    BoundedString( base_path, sizeof( JsonData_t ) ) );
    if ( !cfg )
    {
        SPDLOG_ERROR( "{}", cfg.error().what() );
        return nullptr;
    }
    if ( !AcquireInstanceLock( base_path ) )
    {
        return nullptr;
    }
    GeniusNodeInstance = sgns::GeniusNode::New( cfg.value(), sgns::AccountSource{ sgns::NewAccount{} } );
    if ( !GeniusNodeInstance )
    {
        ReleaseInstanceLock();
        return nullptr;
    }
    return MakeInitReturnValue( base_path );
}

const char *GeniusSDKInitWithKey( const char *base_path, const char *dev_config, const char *eth_private_key )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !base_path || !dev_config || dev_config[0] == '\0' )
    {
        SPDLOG_ERROR( "base_path and dev_config must not be empty!" );
        return nullptr;
    }
    if ( !eth_private_key || eth_private_key[0] == '\0' )
    {
        SPDLOG_ERROR( "eth_private_key must not be empty!" );
        return nullptr;
    }
    auto cfg = ParseDevConfig( BoundedString( dev_config, sizeof( JsonData_t ) ),
                                    BoundedString( base_path, sizeof( JsonData_t ) ) );
    if ( !cfg )
    {
        SPDLOG_ERROR( "{}", cfg.error().what() );
        return nullptr;
    }
    std::string key_copy( eth_private_key );
    if ( !AcquireInstanceLock( base_path ) )
    {
        return nullptr;
    }
    GeniusNodeInstance = sgns::GeniusNode::New( cfg.value(), sgns::AccountSource{ sgns::FromPrivateKey{ key_copy } } );
    if ( !GeniusNodeInstance )
    {
        ReleaseInstanceLock();
        return nullptr;
    }
    return MakeInitReturnValue( base_path );
}

const char *GeniusSDKInitWithMnemonic( const char *base_path, const char *dev_config, const char *mnemonic )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !base_path || !dev_config || dev_config[0] == '\0' )
    {
        SPDLOG_ERROR( "base_path and dev_config must not be empty!" );
        return nullptr;
    }
    if ( !mnemonic || mnemonic[0] == '\0' )
    {
        SPDLOG_ERROR( "mnemonic must not be empty!" );
        return nullptr;
    }
    auto cfg = ParseDevConfig( BoundedString( dev_config, sizeof( JsonData_t ) ),
                                    BoundedString( base_path, sizeof( JsonData_t ) ) );
    if ( !cfg )
    {
        SPDLOG_ERROR( "{}", cfg.error().what() );
        return nullptr;
    }
    std::string mnemonic_copy( mnemonic );
    if ( !AcquireInstanceLock( base_path ) )
    {
        return nullptr;
    }
    GeniusNodeInstance = sgns::GeniusNode::New( cfg.value(),
                                                sgns::AccountSource{ sgns::FromMnemonic{ mnemonic_copy } } );
    if ( !GeniusNodeInstance )
    {
        ReleaseInstanceLock();
        return nullptr;
    }
    return MakeInitReturnValue( base_path );
}

GeniusNodeReturnValue_t GeniusSDKProcess( const JsonData_t jsondata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( jsondata == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        // Job structure errors throw (bad_optional_access chain from
        // ParseBlockSize/ProcessImage); a throw must not escape the FFI
        // boundary - it would terminate the host process.
        try
        {
            auto result = GeniusNodeInstance->ProcessImage( BoundedJobJson( jsondata ) );

            if ( !result.has_value() )
            {
                ret = GENIUS_NODE_ERROR_PROCESS_IMAGE;
                std::cerr << "Error processing image: " << result.error() << std::endl;
                break;
            }
            ret = GENIUS_NODE_RET_OK;
        }
        catch ( const std::exception &e )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            std::cerr << "Error processing image: " << e.what() << std::endl;
            break;
        }
    } while ( 0 );

    return ret;
}

bool GeniusSDKCheckJobValidity( const JsonData_t jsondata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return false;
    }
    if ( jsondata == nullptr )
    {
        return false;
    }
    // Create parses the job and throws on structure errors; a throw must not
    // escape the FFI boundary.
    try
    {
        auto procmgr =
            sgns::sgprocessing::ProcessingManager::Create( BoundedJobJson( jsondata ) );

        return procmgr.has_value();
    }
    catch ( const std::exception &e )
    {
        std::cerr << "GeniusSDKCheckJobValidity: job rejected: " << e.what() << std::endl;
        return false;
    }
}

double GeniusSDKGetGNUSPrice()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return 0;
    }

    auto result = GeniusNodeInstance->GetGNUSPrice();

    if ( !result.has_value() )
    {
        std::cerr << "Error getting gnus price: " << result.error() << std::endl;
        return 0;
    }
    return result.value();
}

const char *GeniusSDKGetVersion()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return nullptr;
    }

    thread_local std::string version;
    version = GeniusNodeInstance->GetVersion();
    return version.c_str();
}

uint64_t GeniusSDKGetBalance( GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return 0;
    }

    return GeniusNodeInstance->GetBalance( sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
}

GeniusTokenValue GeniusSDKGetBalanceGNUS()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusTokenValue tv = {};
    if ( !GeniusNodeInstance )
    {
        std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
        return tv;
    }

    uint64_t raw = GeniusNodeInstance->GetBalance( sgns::TokenID::FromBytes( { 0x00 } ) );

    auto fmt = GeniusNodeInstance->FormatTokens( raw, sgns::TokenID::FromBytes( { 0x00 } ) );
    if ( fmt.has_value() )
    {
        std::strncpy( tv.value, fmt.value().c_str(), sizeof( tv.value ) - 1 );
    }
    else
    {
        std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
    }
    tv.value[sizeof( tv.value ) - 1] = '\0';
    return tv;
}

const char *GeniusSDKGetBalanceGNUSString()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return nullptr;
    }

    uint64_t balance = GeniusNodeInstance->GetBalance( sgns::TokenID::FromBytes( { 0x00 } ) );

    thread_local char buffer[64];

    auto fmtRes = GeniusNodeInstance->FormatTokens( balance, sgns::TokenID::FromBytes( { 0x00 } ) );

    std::string formatted;
    if ( fmtRes.has_value() )
    {
        formatted = fmtRes.value();
    }
    else
    {
        formatted = std::string{};
    }

    std::strncpy( buffer, formatted.c_str(), sizeof( buffer ) - 1 );
    buffer[sizeof( buffer ) - 1] = '\0';
    return buffer;
}

GeniusMatrix GeniusSDKGetOutTransactions()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return { 0, nullptr };
    }

    return matrix_from_vector_of_vector( GeniusNodeInstance->GetOutTransactions() );
}

GeniusMatrix GeniusSDKGetInTransactions()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return { 0, nullptr };
    }

    return matrix_from_vector_of_vector( GeniusNodeInstance->GetInTransactions() );
}

void GeniusSDKFreeTransactions( GeniusMatrix matrix )
{
    for ( uint64_t i = 0; i < matrix.size; ++i )
    {
        free( matrix.ptr[i].ptr );
    }
    free( matrix.ptr );
}

GeniusNodeReturnValue_t GeniusSDKMint( uint64_t      amount,
                                       const char   *transaction_hash,
                                       const char   *chain_id,
                                       GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( transaction_hash == nullptr || chain_id == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto result = GeniusNodeInstance->MintTokens(
            amount,
            BoundedString( transaction_hash, sizeof( JsonData_t ) ),
            BoundedString( chain_id, sizeof( JsonData_t ) ),
            sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_MINT;
            std::cerr << "Error minting tokens: " << result.error() << std::endl;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKMintGNUS( const GeniusTokenValue *amount,
                                           const char             *transaction_hash,
                                           const char             *chain_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( amount == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto parseRes = GeniusNodeInstance->ParseTokens( BoundedString( amount->value, sizeof( GeniusTokenValue ) ),
                                                         sgns::TokenID::FromBytes( { 0x00 } ) );
        if ( !parseRes.has_value() )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            std::cerr << "Error minting tokens, invalid argument: " << parseRes.error() << std::endl;
            break;
        }
        GeniusTokenID gnus_id;
        memset( gnus_id.data, 0, sizeof( gnus_id.data ) );
        ret = static_cast<GeniusNodeReturnValue>(
            GeniusSDKMint( parseRes.value(), transaction_hash, chain_id, gnus_id ) );
    } while ( 0 );

    return ret;
}

GeniusAddress GeniusSDKGetAddress()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusAddress ret = {};

    auto node = GeniusNodeInstance;
    if ( node )
    {
        auto address   = node->GetAddress();
        ret.address[0] = '0';
        ret.address[1] = 'x';
        std::copy( address.cbegin(), address.cend(), &ret.address[2] );
    }

    return ret;
}

GeniusAddress GeniusSDKGetPayoutAddress()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusAddress ret = {};

    auto node = GeniusNodeInstance;
    if ( node )
    {
        auto address = node->GetPayoutAddress();
        if ( address.has_value() && !address.value().empty() )
        {
            auto raw = address.value();
            if ( raw.rfind( "0x", 0 ) == 0 )
            {
                raw = raw.substr( 2 );
            }
            ret = MakeGeniusAddress( raw );
        }
    }

    return ret;
}

GeniusMnemonic GeniusSDKGetMnemonic()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return {};
    }

    auto mnemonic = GeniusNodeInstance->GetMnemonicOfActiveAccount();

    if ( !mnemonic )
    {
        return {};
    }

    GeniusMnemonic ret = {};

    std::copy( mnemonic->cbegin(), mnemonic->cend(), ret.mnemonic );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKTransfer( uint64_t amount, GeniusAddress *dest, GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( dest == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        std::string destination = BoundedString( dest->address, sizeof( GeniusAddress ) );
        auto        result = GeniusNodeInstance->TransferFunds(
            amount,
            destination,
            sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_TRANSFER;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKTransferGNUS( const GeniusTokenValue *amount, GeniusAddress *dest )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( amount == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        if ( dest == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto parseRes = GeniusNodeInstance->ParseTokens( BoundedString( amount->value, sizeof( GeniusTokenValue ) ),
                                                         sgns::TokenID::FromBytes( { 0x00 } ) );
        if ( !parseRes.has_value() )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        GeniusTokenID gnus_id;
        memset( gnus_id.data, 0, sizeof( gnus_id.data ) );
        ret = static_cast<GeniusNodeReturnValue>( GeniusSDKTransfer( parseRes.value(), dest, gnus_id ) );
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKPayDev( uint64_t amount, GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        auto result = GeniusNodeInstance->PayDev( amount,
                                                  sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_PAY_DEV;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

uint64_t GeniusSDKGetCost( const JsonData_t jsondata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return 0;
    }
    if ( jsondata == nullptr )
    {
        return 0;
    }

    // GetProcessCost throws on jobs missing model fields (bad_optional_access
    // chain); a throw must not escape the FFI boundary.
    try
    {
        auto procmgr =
            sgns::sgprocessing::ProcessingManager::Create( BoundedJobJson( jsondata ) );
        if ( !procmgr )
        {
            return 0;
        }
        return GeniusNodeInstance->GetProcessCost( *procmgr.value() );
    }
    catch ( const std::exception &e )
    {
        std::cerr << "GeniusSDKGetCost: job rejected: " << e.what() << std::endl;
        return 0;
    }
}

GeniusTokenValue GeniusSDKGetCostGNUS( const JsonData_t jsondata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusTokenValue tv = {};
    if ( !GeniusNodeInstance || jsondata == nullptr )
    {
        std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
        return tv;
    }

    // GetProcessCost throws on jobs missing model fields; a throw must not
    // escape the FFI boundary.
    try
    {
        auto procmgr =
            sgns::sgprocessing::ProcessingManager::Create( BoundedJobJson( jsondata ) );
        if ( !procmgr )
        {
            std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
            tv.value[sizeof( tv.value ) - 1] = '\0';
            return tv;
        }
        uint64_t rawCost = GeniusNodeInstance->GetProcessCost( *procmgr.value() );

        auto fmt = GeniusNodeInstance->FormatTokens( rawCost, sgns::TokenID::FromBytes( { 0x00 } ) );
        if ( fmt.has_value() )
        {
            std::strncpy( tv.value, fmt.value().c_str(), sizeof( tv.value ) - 1 );
        }
        else
        {
            std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
        }
        tv.value[sizeof( tv.value ) - 1] = '\0';
        return tv;
    }
    catch ( const std::exception &e )
    {
        std::cerr << "GeniusSDKGetCostGNUS: job rejected: " << e.what() << std::endl;
        std::strncpy( tv.value, "0", sizeof( tv.value ) - 1 );
        tv.value[sizeof( tv.value ) - 1] = '\0';
        return tv;
    }
}

GeniusNodeReturnValue_t GeniusSDKShutdown()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_RET_OK;
    if ( GeniusNodeInstance )
    {
        GeniusNodeInstance.reset(); // Explicitly destroy the shared_ptr
        std::cout << "GeniusSDK: GeniusNodeInstance has been shut down\n";
    }
    ReleaseInstanceLock();
    return ret;
}

void GeniusSDKLoadLogConfig()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( GeniusNodeInstance )
    {
        GeniusNodeInstance->LoadLogConfig();
    }
}

void GeniusSDKFree( void *ptr )
{
    free( ptr );
}

GeniusStatusInfo GeniusSDKGetInitializationStatus()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return {};
    }

    auto status = GeniusNodeInstance->GetInitializationStatus();

    return { status.first, strdup( status.second.c_str() ) };
}

const char *GeniusSDKGetAvailableAccounts()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    // +1 for separator
    constexpr uint64_t SECTION_SIZE = GENIUS_SDK_ADDRESS_SIZE + 1;

    if ( !GeniusNodeInstance )
    {
        return nullptr;
    }

    auto accounts = GeniusNodeInstance->GetAvailableAccounts();

    char *ret = reinterpret_cast<char *>( malloc( std::max( accounts.size() * SECTION_SIZE, UINT64_C( 1 ) ) ) );

    for ( size_t i = 0; i < accounts.size(); ++i )
    {
        ret[i * SECTION_SIZE]     = '0';
        ret[i * SECTION_SIZE + 1] = 'x';
        memcpy( &ret[i * SECTION_SIZE + 2], accounts[i].data(), GENIUS_SDK_ADDRESS_SIZE - 2 );
        ret[( i + 1 ) * SECTION_SIZE - 1] = '\n';
    }

    if ( accounts.size() > 0 )
    {
        ret[accounts.size() * SECTION_SIZE - 1] = '\0';
    }
    else
    {
        ret[0] = '\0';
    }

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKAddAccountWithPrivateKey( const char *private_key )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( private_key == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }
    if ( GeniusNodeInstance->AddAccountWithKey( private_key ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusNodeReturnValue_t GeniusSDKAddAccountWithMnemonic( const char *mnemonic )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( mnemonic == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }
    if ( GeniusNodeInstance->AddAccountWithMnemonic(
             BoundedString( mnemonic, GENIUS_SDK_MAX_MNEMONIC_SIZE ) ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusMnemonicAndStatus GeniusSDKAddAccountWithRandomMnemonic()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return { GENIUS_NODE_ERROR_NOT_INITIALIZED, {} };
    }
    auto reply = GeniusNodeInstance->AddAccountWithRandomMnemonic();
    if ( reply.has_error() )
    {
        return { GENIUS_NODE_ERROR_NOT_INITIALIZED, {} };
    }
    GeniusMnemonicAndStatus ret = { GENIUS_NODE_RET_OK, {} };
    std::copy( reply.value().cbegin(), reply.value().cend(), ret.mnemonic );
    return ret;
}

GeniusNodeReturnValue_t GeniusSDKSelectGeniusAccount( const char *public_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( public_address == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }

    if ( GeniusNodeInstance->SelectAccount( public_address ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusNodeReturnValue_t GeniusSDKTransferGeniusAccount( const char *public_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( public_address == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }

    if ( GeniusNodeInstance->TransferAccount( public_address ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusNodeReturnValue_t GeniusSDKMergeGeniusAccount( const char *public_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( public_address == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }

    if ( GeniusNodeInstance->MergeAccount( public_address ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusNodeReturnValue_t GeniusSDKDeleteAccount( const char *public_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( public_address == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }

    if ( GeniusNodeInstance->DeleteAccount( public_address ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusNodeReturnValue_t GeniusSDKSetPayoutAddress( const char *public_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_ERROR_NOT_INITIALIZED;
    }
    if ( public_address == nullptr )
    {
        return GENIUS_NODE_INVALID_ARGUMENT;
    }

    if ( GeniusNodeInstance->SetPayoutAddress( BoundedString( public_address, sizeof( GeniusAddress ) ) ).has_value() )
    {
        return GENIUS_NODE_RET_OK;
    }
    return GENIUS_NODE_INVALID_ARGUMENT;
}

GeniusTransactionManagerState_t GeniusSDKGetTransactionManagerState()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_TM_STATE_CREATING;
    }
    return static_cast<GeniusTransactionManagerState>( GeniusNodeInstance->GetTransactionManagerState() );
}

GeniusNodeState_t GeniusSDKGetNodeState()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return GENIUS_NODE_CREATING;
    }
    return static_cast<GeniusNodeState>( GeniusNodeInstance->GetState() );
}

void *GeniusSDKGetPubSub()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return nullptr;
    }
    return static_cast<void *>( GeniusNodeInstance->GetPubSub().get() );
}

GeniusTransactionStatus_t GeniusSDKGetTransactionStatus( const char *tx_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance || tx_id == nullptr )
    {
        return GENIUS_TX_STATUS_INVALID;
    }

    auto status = GeniusNodeInstance->GetTransactionStatus( BoundedString( tx_id, sizeof( JsonData_t ) ) );

    return static_cast<GeniusTransactionStatus>( static_cast<int>( status ) );
}

GeniusProcessingStatusInfo GeniusSDKGetProcessingStatus()
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    using Status = sgns::processing::ProcessingServiceImpl::Status;

    GeniusProcessingStatusInfo result;
    result.percentage = 0.0f;

    if ( !GeniusNodeInstance )
    {
        result.status = GENIUS_PR_STATUS_DISABLED;
        return result;
    }

    auto status_info = GeniusNodeInstance->GetProcessingStatus();

    switch ( status_info.status )
    {
        case Status::DISABLED:
            result.status = GeniusProcessingStatus::GENIUS_PR_STATUS_DISABLED;
            break;
        case Status::PROCESSING:
            result.status = GeniusProcessingStatus::GENIUS_PR_STATUS_PROCESSING;
            break;
        case Status::IDLE:
            result.status = GeniusProcessingStatus::GENIUS_PR_STATUS_IDLE;
            break;
        default:
            result.status = GeniusProcessingStatus::GENIUS_PR_STATUS_DISABLED;
            break;
    }

    result.percentage = status_info.percentage;
    return result;
}



const char *GeniusSDKGetMyTaskIds( uint64_t limit, uint64_t offset )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance )
    {
        return nullptr;
    }

    auto task_ids = GeniusNodeInstance->GetMyTaskIds( limit, offset );

    if ( task_ids.empty() )
    {
        char *ret = reinterpret_cast<char *>( malloc( 1 ) );
        ret[0]    = '\0';
        return ret;
    }

    // Calculate total size: each ID + '\n' separator, last entry gets '\0' instead
    size_t total_size = 0;
    for ( const auto &id : task_ids )
    {
        total_size += id.size() + 1; // id + separator
    }

    char *ret  = reinterpret_cast<char *>( malloc( total_size ) );
    char *dest = ret;
    for ( size_t i = 0; i < task_ids.size(); ++i )
    {
        memcpy( dest, task_ids[i].data(), task_ids[i].size() );
        dest    += task_ids[i].size();
        *dest++  = ( i + 1 < task_ids.size() ) ? '\n' : '\0';
    }

    return ret;
}

GeniusArray GeniusSDKGetTaskResult( const char *task_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance || task_id == nullptr )
    {
        return { 0, nullptr };
    }

    auto result = GeniusNodeInstance->GetTaskResult( BoundedString( task_id, sizeof( JsonData_t ) ) );
    if ( !result.has_value() )
    {
        return { 0, nullptr };
    }

    std::string serialized;
    if ( !result.value().SerializeToString( &serialized ) )
    {
        return { 0, nullptr };
    }

    uint8_t *buf = reinterpret_cast<uint8_t *>( malloc( serialized.size() ) );
    memcpy( buf, serialized.data(), serialized.size() );

    return { serialized.size(), buf };
}

GeniusNodeReturnValue_t GeniusSDKRegisterChild( const char *main_address, GeniusRegistrationMetadata metadata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( main_address == nullptr || main_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto proto_metadata = ToRegistrationMetadataProto( metadata );
        auto result         =
            GeniusNodeInstance->RegisterChild( BoundedString( main_address, sizeof( GeniusAddress ) ), proto_metadata );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_REGISTRATION;
            std::cerr << "Error registering child: " << result.error() << std::endl;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKGetRegistrationsForMain( const char                        *main_address,
                                                           GeniusRegistrationDiscoveryEntry **out_entries,
                                                           uint64_t                          *out_count )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( out_entries != nullptr )
    {
        *out_entries = nullptr;
    }
    if ( out_count != nullptr )
    {
        *out_count = 0;
    }

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( main_address == nullptr || main_address[0] == '\0' || out_entries == nullptr || out_count == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto result = GeniusNodeInstance->GetRegistrationsForMain( BoundedString( main_address, sizeof( GeniusAddress ) ) );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_REGISTRATION;
            std::cerr << "Error getting registrations for main: " << result.error() << std::endl;
            break;
        }

        const auto &entries = result.value();
        *out_count           = entries.size();

        if ( !entries.empty() )
        {
            auto *array = reinterpret_cast<GeniusRegistrationDiscoveryEntry *>(
                malloc( entries.size() * sizeof( GeniusRegistrationDiscoveryEntry ) ) );

            for ( size_t i = 0; i < entries.size(); ++i )
            {
                array[i].child_address = MakeGeniusAddress( entries[i].child_addr );
                array[i].main_address  = MakeGeniusAddress( entries[i].main_addr );
                array[i].sequence      = entries[i].sequence;
                array[i].metadata      = FromRegistrationMetadataProto( entries[i].metadata );
            }

            *out_entries = array;
        }

        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

uint64_t GeniusSDKGetChildBalance( const char *child_address, GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance || child_address == nullptr )
    {
        return 0;
    }

    return GeniusNodeInstance->GetChildBalance( BoundedString( child_address, sizeof( GeniusAddress ) ),
                                                sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
}

uint64_t GeniusSDKGetChildBalanceAll( const char *child_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    if ( !GeniusNodeInstance || child_address == nullptr )
    {
        return 0;
    }

    return GeniusNodeInstance->GetChildBalance( BoundedString( child_address, sizeof( GeniusAddress ) ) );
}

GeniusNodeReturnValue_t GeniusSDKFundChild( uint64_t amount, const char *child_address, GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( child_address == nullptr || child_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto result = GeniusNodeInstance->TransferFunds(
            amount,
            BoundedString( child_address, sizeof( GeniusAddress ) ),
            sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_TRANSFER;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKFundChildGNUS( const GeniusTokenValue *amount, const char *child_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( amount == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        if ( child_address == nullptr || child_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto parseRes = GeniusNodeInstance->ParseTokens( BoundedString( amount->value, sizeof( GeniusTokenValue ) ),
                                                         sgns::TokenID::FromBytes( { 0x00 } ) );
        if ( !parseRes.has_value() )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        GeniusTokenID gnus_id;
        memset( gnus_id.data, 0, sizeof( gnus_id.data ) );
        ret = static_cast<GeniusNodeReturnValue>( GeniusSDKFundChild( parseRes.value(), child_address, gnus_id ) );
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKRecoverFromChild( uint64_t amount, const char *child_address, GeniusTokenID token_id )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( child_address == nullptr || child_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto result = GeniusNodeInstance->RecoverFromChild( BoundedString( child_address, sizeof( GeniusAddress ) ), amount,
            sgns::TokenID::FromBytes( token_id.data, sizeof( token_id.data ) ) );
        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_TRANSFER;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKRecoverFromChildGNUS( const GeniusTokenValue *amount, const char *child_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( amount == nullptr )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        if ( child_address == nullptr || child_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto parseRes = GeniusNodeInstance->ParseTokens( BoundedString( amount->value, sizeof( GeniusTokenValue ) ),
                                                         sgns::TokenID::FromBytes( { 0x00 } ) );
        if ( !parseRes.has_value() )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        GeniusTokenID gnus_id;
        memset( gnus_id.data, 0, sizeof( gnus_id.data ) );
        ret = static_cast<GeniusNodeReturnValue>(
            GeniusSDKRecoverFromChild( parseRes.value(), child_address, gnus_id ) );
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKDetachChild( GeniusRegistrationMetadata metadata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        auto proto_metadata = ToRegistrationMetadataProto( metadata );
        auto result         = GeniusNodeInstance->DetachChild( proto_metadata );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_REGISTRATION;
            std::cerr << "Error detaching child: " << result.error() << std::endl;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKReplaceMain( const char *new_main_address, GeniusRegistrationMetadata metadata )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( new_main_address == nullptr || new_main_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto proto_metadata = ToRegistrationMetadataProto( metadata );
        auto result         = GeniusNodeInstance->ReplaceMain( std::string( new_main_address ), proto_metadata );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_REGISTRATION;
            std::cerr << "Error replacing main: " << result.error() << std::endl;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}

GeniusNodeReturnValue_t GeniusSDKRevokeChild( const char *child_address )
{
    const std::lock_guard<std::recursive_mutex> lock( GeniusSDKMutex );

    GeniusNodeReturnValue ret = GENIUS_NODE_ERROR_NOT_INITIALIZED;
    do
    {
        if ( !GeniusNodeInstance )
        {
            break;
        }
        if ( child_address == nullptr || child_address[0] == '\0' )
        {
            ret = GENIUS_NODE_INVALID_ARGUMENT;
            break;
        }
        auto result = GeniusNodeInstance->RevokeChild( BoundedString( child_address, sizeof( GeniusAddress ) ) );

        if ( !result.has_value() )
        {
            ret = GENIUS_NODE_ERROR_REGISTRATION;
            std::cerr << "Error revoking child: " << result.error() << std::endl;
            break;
        }
        ret = GENIUS_NODE_RET_OK;
    } while ( 0 );

    return ret;
}
