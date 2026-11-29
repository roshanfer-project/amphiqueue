#pragma once

#include "buffer.h"
#include "buffer_manager.h"
#include "config.h"
#include "connection.h"
#include "connection_enums.h"
#include "fast_map.hpp"
#include "ingress.h"
#include "ppm_queue.h"
#include "ring_wrapper.h"
#include "rlp_core.h"
#include "rpc_mapper.h"
#include "rpc_message.h"
#include "rpc_queue.h"
#include "stats.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

class AddConnectionException : public std::runtime_error {
public:
  AddConnectionException(std::unique_ptr<HTTPConnection> &ex_conn)
      : std::runtime_error(""), conn(ex_conn) {}

  std::unique_ptr<HTTPConnection> &conn;
};

class ConnectionNotUPException : public std::runtime_error {
public:
  ConnectionNotUPException(std::unique_ptr<HTTPConnection> &ex_conn)
      : std::runtime_error(""), conn(ex_conn) {}

  std::unique_ptr<HTTPConnection> &conn;
};

class UpstreamRouteMapper {
public:
  UpstreamRouteMapper();
  void add_route(std::string);
  ConnectionPool &get_pool(const std::string &);

private:
  std::unordered_map<std::string, ConnectionPool> map;
};

enum class FanOutType : char {
  SEQUENTIAL = 0x01,
  PARALELL = 0x02,
  DYNAMIC = 0x03
};

static inline FanOutType value_to_fanout_type(const char value) {
  FanOutType fanout_type;
  switch (value) {
  case 0x01:
    fanout_type = FanOutType::SEQUENTIAL;
    break;
  case 0x02:
    fanout_type = FanOutType::PARALELL;
    break;
  case 0x03:
    fanout_type = FanOutType::DYNAMIC;
    break;
  default:
    LOG(FATAL) << "Wrong value for fanout type";
  }
  return fanout_type;
}

class State {

public:
  State(Config, RingWrapper &, BufferManager &, RPCMapper &, RPCQueue &,
        std::unordered_map<ConnectionType, std::shared_ptr<Listener>> &,
        Ingress &, rlp::Core &, std::string &, int, Stats &);
  void forward(ConnectionType, ConnectionDirection);
  void remove_connection(std::shared_ptr<HTTPConnection>);

  // RLP-related functions
  void dispatch_rlp_recv(const std::unique_ptr<Buffer> &);
  void protocol_client(bool is_credit_grant, const std::unique_ptr<Buffer> &);

  void ingress_pre_credit();
  void ingress_post_credit(const std::unique_ptr<Buffer> &);

  /*Write request/response from connection's internal state to buffers.
  For HTTP/2 it also writes setting/ping/etc frames.*/
  void write_http(std::shared_ptr<HTTPConnection>);
  bool forward_request(std::shared_ptr<HTTPConnection>,
                       std::shared_ptr<RPCMessage>);
  std::shared_ptr<HTTPConnection> route_request(ConnectionType, int32_t, int,
                                                RPCID);
  void dump_entire_state();
  int get_sockfd() { return sockfd; }

private:
  // RLP-related functions
  void send_credit_request(struct sockaddr_in, const std::string &, size_t,
                           RPCID, Priority, FanOutType);
  std::unique_ptr<Buffer>
  prepare_credit_return(const std::unique_ptr<Buffer> &);
  std::tuple<const std::string &, bool, size_t, RPCID, FanOutType>
  credit_post_process(const std::unique_ptr<Buffer> &);
  // Sends the datagrams the core asked for, then clears `acts`.
  void apply();
  void fanout_req_management(RPCID, const std::string &, FanOutType,
                             const std::unique_ptr<Buffer> &);
  void send_sub_request(std::shared_ptr<RPCMessage>, RPCID);
  void fanout_res_credit_management(RPCID);

private:
  Config config;
  ConnectionPool ingress_pool;
  UpstreamRouteMapper upstream_route_mapper;
  RingWrapper &ring;
  BufferManager &buffer_manager;
  int sockfd; // UDP socket file descriptor
  RPCMapper &rpc_mapper;
  RPCQueue &rpc_queue;
  std::unordered_map<ConnectionType, std::shared_ptr<Listener>> &listeners;
  PPMQueue ppm_queue;
  Ingress &ingress;

  rlp::Core &core;
  rlp::Actions acts;
  uint32_t drops = 0; // updated only when config.is_ingress

public:
  std::string &ingress_service;
  Stats &stats;
};