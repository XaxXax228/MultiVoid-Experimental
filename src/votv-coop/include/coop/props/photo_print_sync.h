#pragma once
#include "coop/net/protocol.h"
#include <cstdint>
#include <string>
namespace coop::net {class Session;}
namespace coop::photo_print_sync {
void OnChunk(net::Session& s,uint8_t sender,const net::BlobChunkPayload& part);
void Tick(net::Session& s);
void OnDisconnect();
void OnPeerGone(uint8_t slot);
void Expect(void* actor,const std::wstring& key,uint8_t sender);
void Publish(net::Session& s,void* actor,const std::wstring& key,int peer);
int BindIncoming(void* actor,const std::wstring& key,bool authority);
}

