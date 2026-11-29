#pragma once

#include "buffer.h"
#include "buffer_manager.h"
#include "config.h"
#include "connection.h"
#include "connection_enums.h"
#include "fast_map.hpp"
#include "ingress.h"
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

class State {

public:
  State(Config, RingWrapper &, BufferManager &, RPCMapper &, RPCQueue &,
        std::unordered_map<ConnectionType, std::shared_ptr<Listener>> &,
        Ingress &, rlp::Core &, std::string &, int, Stats &);
  void forward(ConnectionType, ConnectionDirection);
  void remove_connection(std::shared_ptr<HTTPConnection>);

  // RLP-related functions
  void dispatch_rlp_recv(const std::unique_ptr<Buffer> &);
  // Hands the app's new sub-requests to the core, which asks for credits.
  void new_rpcs();

  /*Write request/response from connection's internal state to buffers.
  For HTTP/2 it also writes setting/ping/etc frames.*/
  void write_http(std::shared_ptr<HTTPConnection>);
  bool forward_request(std::shared_ptr<HTTPConnection>,
                       std::shared_ptr<RPCMessage>);
  std::shared_ptr<HTTPConnection> route_request(ConnectionType, int32_t, int,
                                                ReplicaIndex);
  void dump_entire_state();
  int get_sockfd() { return sockfd; }

private:
  // Ingress: asks the core to admit each new client request; 503s the rest.
  void ingress_requests();
  // Sends the sub-request the core released, then the datagrams it asked
  // for, then clears `acts`.
  void apply();
  void send_sub_request(std::shared_ptr<RPCMessage>, ReplicaIndex);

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
  Ingress &ingress;

  rlp::Core &core;
  rlp::Actions acts;
  uint32_t drops = 0; // updated only when config.is_ingress

public:
  std::string &ingress_service;
  Stats &stats;
};