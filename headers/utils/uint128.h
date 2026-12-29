#pragma once

#ifndef __SIZEOF_INT128__
    #include <boost/multiprecision/cpp_int.hpp>
#endif

// MSVC has no integer of 128 bits. Penalties, weights and quorums must be equal on every node, and the `uint128`
// test compares the two types
#ifdef __SIZEOF_INT128__
__extension__ using UInt128 = unsigned __int128;
#else
using UInt128 = boost::multiprecision::uint128_t;
#endif
