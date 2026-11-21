/**
 * @file    make_genius_address.hpp
 * @brief   Shared helper that fills a GeniusAddress from a stored address string.
 *
 * Pulled out of GeniusSDK.cpp's anonymous namespace (untestable there) so the
 * stress harness and tests can compile the real function directly.
 */
#pragma once

#include "GeniusSDK.h"

#include <algorithm>
#include <cstddef>
#include <string>

namespace sdk_detail
{
    /// Build the "0x"-prefixed GeniusAddress value. Legacy child registrations
    /// store main/child addresses WITH their "0x" prefix (130 chars), and
    /// GeniusSDKGetRegistrationsForMain feeds those strings here on every poll,
    /// so an unchecked prepend ran 1 byte past char[131] and left no NUL
    /// terminator inside the array. Strip an existing prefix and bound the
    /// copy: the payload fits GENIUS_SDK_ADDRESS_SIZE - 2 chars and the
    /// zero-init provides the terminating NUL.
    inline GeniusAddress MakeGeniusAddress( const std::string &address )
    {
        GeniusAddress ret = {};

        ret.address[0] = '0';
        ret.address[1] = 'x';

        size_t start = 0;
        if ( address.size() >= 2 && ( address.compare( 0, 2, "0x" ) == 0 || address.compare( 0, 2, "0X" ) == 0 ) )
        {
            start = 2;
        }
        const size_t payload = std::min( address.size() - start, size_t( GENIUS_SDK_ADDRESS_SIZE - 2 ) );
        std::copy_n( address.cbegin() + start, payload, &ret.address[2] );

        return ret;
    }
}
