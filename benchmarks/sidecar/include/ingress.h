#pragma once

#include "rpc_mapper.h"
#include "rpc_message.h"
#include "rpc_queue.h"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

// The ingress's RPC side: id and header injection, the 503 path, and the
// admitted RPCs. rlp::Core decides admission and which RPC goes next.
class Ingress {
public:
  Ingress(int, std::string &, RPCMapper &, RPCQueue &);
  ~Ingress();

  // Adds the rpc-id (which sets the local id), priority and deadline headers.
  void add_headers(const std::shared_ptr<RPCMessage> &);
  // Holds an admitted RPC until the core releases it.
  void push(std::shared_ptr<RPCMessage>);
  // The RPC the core released; the core releases in admission order.
  std::shared_ptr<RPCMessage> pop(RPCID);
  // Answers a rejected request with 503.
  void drop_rpc(std::shared_ptr<RPCMessage>);
  size_t size();
  const std::string &expected_service() const { return ingress_service; }
  void dump_state();

private:
  void add_rpc_id_header(const std::shared_ptr<RPCMessage> &);
  void add_priority_header(const std::shared_ptr<RPCMessage> &);
  void add_deadline_header(const std::shared_ptr<RPCMessage> &);

  RPCMapper &rpc_mapper;
  RPCQueue &rpc_queue;
  std::deque<std::shared_ptr<RPCMessage>> queue;
  int32_t priority;
  int32_t drop_id;
  int drop_fd;
  RPCID last_rpc_id;
  const uint8_t *RPC_ID_HEADER_NAME =
      reinterpret_cast<const uint8_t *>("rpc-id");
  const uint8_t *PRIORITY_HEADER_NAME =
      reinterpret_cast<const uint8_t *>("priority");
  const uint8_t *DEADLINE_HEADER_NAME =
      reinterpret_cast<const uint8_t *>("deadline");
  const size_t RPC_ID_HEADER_NAME_LEN = 7;
  const size_t PRIORITY_HEADER_NAME_LEN = 9;
  const size_t DEADLINE_HEADER_NAME_LEN = 9;
  std::array<char, 32> rpc_id_header_value;
  std::array<char, 32> priority_header_value;
  std::array<char, 32> deadline_header_value;
  std::string &ingress_service;
};