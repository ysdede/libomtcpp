// Copyright (c) 2026 Zero Density. Licensed under the MIT License.
#pragma once
#include "OMTProtocol.h"
#include "OMTConstants.h"
#include <cstddef>
#include <cstring>
#include <vector>

namespace omt {
static_assert(sizeof(AudioExtHeader)==24, "FPA1 wire header is 24 bytes");
static_assert(offsetof(AudioExtHeader,samplesPerChannel)==8 &&
              offsetof(AudioExtHeader,channels)==12 &&
              offsetof(AudioExtHeader,activeChannels)==16, "FPA1 field order");

inline bool audioSize(int channels, int samples, size_t& bytes) {
    if(channels<1 || channels>32 || samples<1)return false;
    const uint64_t size=static_cast<uint64_t>(channels)*static_cast<uint64_t>(samples)*4;
    if(size>static_cast<uint64_t>(Constants::AUDIO_MAX_SIZE))return false;
    bytes=static_cast<size_t>(size);return true;
}

// Silence is an all-zero byte plane, matching libomtnet. Negative zero, NaN,
// infinities and subnormal samples retain their original bit representation.
inline bool encodeAudio(const void* data, int length, int channels, int samples,
                        std::vector<uint8_t>& output, uint32_t& active) {
    size_t bytes=0;
    if(!data || length<0 || !audioSize(channels,samples,bytes) ||
       static_cast<size_t>(length)<bytes)return false;
    const size_t plane=static_cast<size_t>(samples)*4;
    const auto* input=static_cast<const uint8_t*>(data);
    output.clear();output.reserve(bytes);active=0;
    for(int ch=0;ch<channels;++ch) {
        const uint8_t* p=input+ch*plane;bool used=false;
        const size_t words=plane/sizeof(uint64_t);
        for(size_t i=0;i<words;++i){
            uint64_t val;
            std::memcpy(&val,p+i*sizeof(uint64_t),sizeof(uint64_t));
            if(val){used=true;break;}
        }
        if(!used){
            for(size_t j=words*sizeof(uint64_t);j<plane;++j)if(p[j]){used=true;break;}
        }
        if(used){active|=uint32_t{1}<<ch;output.insert(output.end(),p,p+plane);}
    }
    return true;
}

inline bool decodeAudio(const AudioExtHeader& header, const uint8_t* data, size_t length,
                        std::vector<uint8_t>& output) {
    size_t bytes=0;
    if(header.codec!=Codec::FPA1 || header.sampleRate<=0 ||
       !audioSize(header.channels,header.samplesPerChannel,bytes))return false;
    const uint32_t allowed=header.channels==32 ? UINT32_MAX : (uint32_t{1}<<header.channels)-1;
    if(header.activeChannels & ~allowed)return false;
#if defined(__GNUG__) || defined(__clang__)
    const unsigned count = static_cast<unsigned>(__builtin_popcount(header.activeChannels));
#else
    // MSVC's __popcnt exists only on x86 and x64 and needs a POPCNT CPU, so MSVC (ARM64 included) counts the bits portably.
    uint32_t bits=header.activeChannels;
    bits=bits-((bits>>1)&0x55555555u);
    bits=(bits&0x33333333u)+((bits>>2)&0x33333333u);
    const unsigned count=static_cast<unsigned>((((bits+(bits>>4))&0x0F0F0F0Fu)*0x01010101u)>>24);
#endif
    const size_t plane=static_cast<size_t>(header.samplesPerChannel)*4;
    if(length!=count*plane || (length && !data))return false;
    if(output.size()!=bytes)output.resize(bytes);
    size_t offset=0;
    for(int ch=0;ch<header.channels;++ch){
        if(header.activeChannels&(uint32_t{1}<<ch)){
            std::memcpy(output.data()+ch*plane,data+offset,plane);offset+=plane;
        } else {
            std::memset(output.data()+ch*plane,0,plane);
        }
    }
    return true;
}
}
