#include "state.h"
#include "buffer.h"
#include "buffer_manager.h"
#include "config.h"
#include "connection.h"
#include "connection_enums.h"
#include "fast_map.hpp"
#include "glog/logging.h"
#include "ring_wrapper.h"
#include "rpc_mapper.h"
#include "rpc_message.h"
#include "rpc_queue.h"
#include "stats.h"
#include <algorithm>
#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <errno.h>
#include <exception>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef SIDECAR_METRICS
#include "metrics.h"
#endif

// Microseconds from t to now; FATAL if t is in the future.
static int32_t us_since(std::chrono::steady_clock::time_point t,
                        std::chrono::steady_clock::time_point now) {
  if (t > now) {
    LOG(FATAL) << "Service time is negative";
  }
  return (int32_t)std::chrono::duration_cast<std::chrono::microseconds>(now -
                                                                        t)
      .count();
}

UpstreamRouteMapper::UpstreamRouteMapper() : map() {}

void UpstreamRouteMapper::add_route(std::string service) {
  if (map.find(service) == map.end()) {
    map.emplace(service, ConnectionPool(ConnectionType::EGRESS));
  }
}

ConnectionPool &UpstreamRouteMapper::get_pool(const std::string &service) {
  if (map.find(service) == map.end()) {
    if (map.find("*") != map.end()) {
      return map.at("*");
    }
    // log keys
    for (const auto &[key, _] : map) {
      LOG(INFO) << "Available route: " << key;
    }
    LOG(FATAL) << "Service not found in routing table: " << service;
  } else {
    return map.at(service);
  }
}

State::State(Config parsed_config, RingWrapper &ring_ref,
             BufferManager &buffer_manager_ref, RPCMapper &mapper_ref,
             RPCQueue &queue_ref,
             std::unordered_map<ConnectionType, std::shared_ptr<Listener>>
                 &listeners_ref,
             Ingress &ingress_ref, rlp::Core &core_ref,
             std::string &ingress_service_ref, int /*thread_id*/,
             Stats &stats_ref)
    : config(parsed_config), ingress_pool(ConnectionType::INGRESS),
      upstream_route_mapper(), ring(ring_ref),
      buffer_manager(buffer_manager_ref), rpc_mapper(mapper_ref),
      rpc_queue(queue_ref), listeners(listeners_ref), ingress(ingress_ref), core(core_ref),
      ingress_service(ingress_service_ref), stats(stats_ref) {

  if (config.buffer_size > HTTP1Connection_BUF_SIZE) {
    LOG(FATAL) << "Buffer size cannot be larger than "
               << HTTP1Connection_BUF_SIZE;
  }

  for (const auto &[route, info] : config.routing) {
    upstream_route_mapper.add_route(route);
    auto &pool = upstream_route_mapper.get_pool(route);
    int n_conn =
        config.is_ingress ? config.ingress_pool_connections.value() : 1;
    auto http_type = config.is_ingress ? HTTP::HTTP1 : HTTP::HTTP2;

    // The core resolved and ordered the replicas; a Release names one by its
    // index in that order.
    ReplicaIndex index = 0;
    for (auto addr : core.replicas(core.route(route))) {
      auto &replica = pool.add_replica(addr);
      if (replica->get_index() != index++) {
        LOG(FATAL) << "replica index of " << route
                   << " differs from the core's";
      }
      for (int i = 0; i < n_conn; i++) {
        auto conn = replica->add_connection(
            info.upstream.host, info.upstream.port, &rpc_mapper, &rpc_queue,
            http_type, &stats, &addr);

        // prepare connect
        ring.prepare_connect(std::move(conn), buffer_manager.get_user_data());
      }
    }
  }

  for (const auto &[service, info] : config.mapping) {
    /* local_state.local_concurrency_limit.set(service,
                                            (uint32_t)config.global_limit); */

    // for ingress, we should have the same name for hosted services and
    // downstream services
    if (config.is_ingress) {
      if (info.downstreams.size() != 1 || info.downstreams.at(0) != service) {
        LOG(FATAL) << "For hosted service: " << service
                   << ", downstreams: " << info.downstreams.at(0)
                   << " but should be the same";
      }
    }
  }

  /*
  Since HTTP/1.1 does not support multiplexing, we need to create at least
  global_limit connections for ingress requests. In the case of HTTP/2, we can
  easilly go up to 100 concurrent streams, but global_limit will limit the
  number concurrent streams.
  */
  int n_conn;
  if (config.is_frontend) {
    n_conn = config.frontend_pool_connections.value();
  } else if (!config.is_ingress) {
    n_conn = 1; // HTTP/2 connections can multiplex multiple streams
  }

  if (!config.is_ingress) {
    VLOG(2) << "Creating " << n_conn << " connections for INGRESS requests";
    auto ingress_host_list = name_resolver(config.ingress_upstream_host,
                                           config.ingress_upstream_port);
    if (ingress_host_list.size() != 1) {
      LOG(FATAL) << "got more than one address for INGRESS UPSREAM host";
    }
    auto ingress_replica_pool =
        ingress_pool.add_replica(ingress_host_list.at(0));
    for (int i = 0; i < n_conn; i++) {
      auto conn = ingress_replica_pool->add_connection(
          config.ingress_upstream_host, config.ingress_upstream_port,
          &rpc_mapper, &rpc_queue,
          (config.is_ingress || config.is_frontend) ? HTTP::HTTP1 : HTTP::HTTP2,
          &stats, &ingress_host_list.at(0));

      // prepare connect
      ring.prepare_connect(std::move(conn), buffer_manager.get_user_data());
    }
  }

  // RLP UDP: mesh binds well-known port + SO_REUSEPORT; ingress stays unbound
  // so credit replies return to the per-thread ephemeral source of each Credit
  // Request.
  sockfd = socket(AF_INET, SOCK_DGRAM, 0);
  if (sockfd < 0) {
    LOG(FATAL) << "Failed to create socket";
  }
  if (!config.is_ingress) {
    int reuse = 1;
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) <
        0) {
      LOG(FATAL) << "Failed to set SO_REUSEPORT on RLP socket: "
                 << strerror(errno);
    }
    struct sockaddr_in rlp_addr{};
    rlp_addr.sin_family = AF_INET;
    rlp_addr.sin_port = htons(config.ingress_listener_port);
    rlp_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sockfd, reinterpret_cast<struct sockaddr *>(&rlp_addr),
             sizeof(rlp_addr)) < 0) {
      LOG(FATAL) << "Failed to bind RLP UDP socket to port "
                 << config.ingress_listener_port << ": " << strerror(errno);
    }
  }

  LOG(INFO) << "global_limit: " << core.credit_queue().global_limit();
  for (const auto &service : get_hosted_services(parsed_config)) {
    LOG(INFO) << "per_endpoint_limit for " << service << ": "
              << core.credit_queue().limit(core.ep(service));
  }
}

void State::write_http(std::shared_ptr<HTTPConnection> conn) {
  if (conn->want_write() == 0) {
    return;
  }
  VLOG(3) << "Starting to write batch of HTTP data on fd: " << conn->get_fd();

  if (conn->http() == HTTP::HTTP2) {
    std::unique_ptr<Buffer> send_buffer;
    bool write_flag = false;
    while (conn->want_write()) {
      if (!send_buffer) {
        send_buffer = buffer_manager.get_buffer();
      }

      try {
        conn->http_write(send_buffer);
      } catch (const BufferFullException &e) {
        // prepare existing buffer for write
        ring.prepare_write(conn, std::move(send_buffer),
                           buffer_manager.get_user_data());
        // get a new buffer
        send_buffer = buffer_manager.get_buffer();
        // write into new one
        if ((size_t)e.written >
            send_buffer->get_size() - send_buffer->get_filled()) {
          LOG(FATAL) << "Buffer too small for a single write, written: "
                     << e.written
                     << ", buffer size: " << send_buffer->get_size()
                     << ", filled: " << send_buffer->get_filled();
        }
        std::copy_n(e.outbuf_ptr, (size_t)e.written,
                    send_buffer->data.begin() +
                        (long)send_buffer->get_filled());
        send_buffer->set_filled(send_buffer->get_filled() + (size_t)e.written);
      }

      if (send_buffer->get_filled() == 0) {
        buffer_manager.free_buffer(std::move(send_buffer));
        break;
      }
      write_flag = true;
    }

    if (write_flag) {
      // prepare write (to write the request)
      ring.prepare_write(conn, std::move(send_buffer),
                         buffer_manager.get_user_data());
    }
  } else if (conn->http() == HTTP::HTTP1) {
    while (conn->want_write()) {
      auto send_buffer = buffer_manager.get_buffer();
      try {
        conn->http_write(send_buffer);
      } catch (const BufferFullException &e) {
        // NOTE: This should not happen (fix it like HTTP/2 if you have to)
        LOG(FATAL) << "Buffer full, written: " << e.written
                   << ", buffer size: " << send_buffer->get_size()
                   << ", filled: " << send_buffer->get_filled();
        break;
      }
      // conn->http_write(send_buffer);
      if (send_buffer->get_filled() == 0) {
        buffer_manager.free_buffer(std::move(send_buffer));
        break;
      }

      ring.prepare_write(conn, std::move(send_buffer),
                         buffer_manager.get_user_data());
    }
  } else {
    LOG(FATAL) << "Unknown HTTP type";
  }

  VLOG(3) << "Finished writing batch of HTTP data written on fd: "
          << conn->get_fd();
}

std::shared_ptr<HTTPConnection> State::route_request(ConnectionType type,
                                                     int32_t ds_stream_id,
                                                     int ds_fd,
                                                     ReplicaIndex replica) {
  // get the RPC message
  auto rpc = rpc_mapper.get_ds_rpc(type, ds_stream_id, ds_fd);
  try {
    std::shared_ptr<HTTPConnection> conn;
    if (type == ConnectionType::INGRESS) {
      conn = ingress_pool.lb()->get_any_conn();
    } else {
      // any idle connection to the replica that granted the credit
      conn = upstream_route_mapper.get_pool(rpc->get_service())
                 .get_replica_pool(replica)
                 ->get_any_conn();
    }

    if (conn->get_status() == ConnectionStatus::TEARDOWN) {
      LOG(WARNING)
          << "Connection is in TEARDOWN state. Starting a new connection.";
      throw NoConnectionException("Connection is in TEARDOWN state");
    } else if (conn->get_status() == ConnectionStatus::DOWN) {
      LOG(WARNING) << "Connection is in DOWN state.";
      // put the RPC message back in the queue
      rpc_queue.enqueue(type, ConnectionDirection::DOWNSTREAM, rpc->get_ds_fd(),
                        rpc->get_ds_stream_id());
      return nullptr;
    }

    // update RPC message metadata
    rpc->set_us_fd(conn->get_fd());

    VLOG(3) << "Routing request"
            << " of type: " << type_to_str(type)
            << " service: " << rpc->get_service() << " message (" << ds_fd
            << "," << ds_stream_id << ") to fd: " << conn->get_fd();

    return conn;
  } catch (NoConnectionException &e) {
    dump_entire_state();
    LOG(FATAL) << "No connection available for routing request: " << e.what()
               << " type: " << type_to_str(type)
               << " service: " << rpc->get_service();
  } catch (const std::exception &e) {
    LOG(FATAL) << "Error in routing, " << e.what();
  }
}

bool State::forward_request(std::shared_ptr<HTTPConnection> conn,
                            std::shared_ptr<RPCMessage> rpc) {
  // get an upstream connection
  try {

    if (conn->type == ConnectionType::INGRESS) {
      rpc->set_local_id_header();
    }

    // submit the request
    rpc->set_us_stream_id(conn->submit_request(rpc));

    // check if the request has an ID
    if (rpc->get_local_id() == -1 && !config.is_plain_frontend) {
      rpc->dump_req_headers();
      LOG(FATAL) << "Request has no ID (probably service does not provide IDs "
                    "or perhanps you should set is_plain_frontend to true)";
    }
    if (rpc->get_priority() == -1 && !config.is_plain_frontend) {
      rpc->dump_req_headers();
      LOG(FATAL)
          << "Request has no priority (probably service does not provide "
             "priorities or perhanps you should set is_plain_frontend "
             "to true)";
    }

    // update the mapping
    rpc_mapper.route(conn->type, rpc->get_ds_stream_id(), rpc->get_ds_fd(),
                     rpc->get_us_stream_id(), conn->get_fd());

    // flush the request
    write_http(conn);

    VLOG(3) << "Submitted request on stream " << rpc->get_us_stream_id();
    return true;
  } catch (NoConnectionException &e) {
    LOG(FATAL) << "No connection available. Starting a new connection.";
  } catch (std::exception &e) {
    LOG(FATAL) << "Error in forwarding request: " << e.what()
               << " type: " << type_to_str(conn->type)
               << " stream_id: " << rpc->get_ds_stream_id()
               << " fd: " << rpc->get_ds_fd();
  }
}

void State::forward(ConnectionType type, ConnectionDirection direction) {
  if (type == ConnectionType::EGRESS &&
      direction == ConnectionDirection::DOWNSTREAM) {
    // we don't route EGRESS DOWNSTREAM requests (handled by `new_rpcs`)
    return;
  }
  if (rpc_queue.empty(type, direction)) {
    return;
  }
  VLOG(3) << "Starting forwarding on type " << type_to_str(type)
          << " and direction " << direction_to_str(direction);

  // check if we have any RPC message in the queue
  while (!rpc_queue.empty(type, direction)) {
    auto [src_fd, src_stream_id] = rpc_queue.dequeue(type, direction);
    VLOG(3) << "Forwarding message (" << src_fd << "," << src_stream_id
            << ") of type " << type_to_str(type) << " and direction "
            << direction_to_str(direction);

    if (direction == ConnectionDirection::DOWNSTREAM) {
      // we are dealing with a request (INGRESS-DOWNSTREAM)

      auto conn = route_request(type, src_stream_id, src_fd, 0 /*placeholder*/);
      auto rpc = rpc_mapper.get_ds_rpc(type, src_stream_id, src_fd);

      if (!forward_request(conn, rpc)) {
        break;
      }
      VLOG(1) << "RPCForward: INGRESS request "
              << "| service: " << rpc->get_service()
              << "| id: " << rpc->get_id_string();

    } else if (direction == ConnectionDirection::UPSTREAM) {
      // we are dealing with a response

      if (listeners.at(type)->no_connections()) {
        LOG(WARNING) << "No " << listeners.at(type)->type_to_str()
                     << " connections available";
        VLOG(1) << "Finished routing on type " << type_to_str(type)
                << " and direction " << direction_to_str(direction);
        return;
      }

      // get the RPC message
      auto rpc = rpc_mapper.get_us_rpc(type, src_stream_id, src_fd);
      int32_t ds_stream_id = rpc->get_ds_stream_id();
      int ds_fd = rpc->get_ds_fd();
      try {
        auto conn = listeners.at(type)->get_connection(rpc->get_ds_fd());

        // update stats
        if (!rpc->is_drop()) {
          if (rpc->get_local_id() == -1 && !config.is_plain_frontend) {
            LOG(FATAL)
                << "Response has no ID (probably service does not provide "
                   "IDs "
                   "or perhanps you should set is_plain_frontend to true)";
          }
          const auto now = std::chrono::steady_clock::now();
          // Error responses update no service time, as in report_latency.
          const auto service_us =
              rpc->is_error()
                  ? std::nullopt
                  : std::optional<int32_t>(us_since(rpc->req_for_time, now));
          if (type == ConnectionType::EGRESS) {
            if (config.is_ingress) {
              std::optional<rlp::ResponseTimes> t;
              if (service_us) {
                t = rlp::ResponseTimes{*service_us,
                                       us_since(rpc->req_rcv_time, now)};
              }
              core.on_ingress_response(t, now);
            } else {
              core.on_sub_res_in(rpc->get_local_id(),
                                 core.route(rpc->get_service()), service_us,
                                 now);
            }
          } else if (type == ConnectionType::INGRESS) {
            core.on_full_res_out(rpc->get_local_id(),
                                 core.ep(rpc->get_service()), service_us, now,
                                 acts);
            apply();
          }

          if (VLOG_IS_ON(1)) {
            if (type == ConnectionType::EGRESS) {
              VLOG(1) << "RPCForward: EGRESS response "
                      << "| service: " << rpc->get_service()
                      << "| id: " << rpc->get_id_string();
            } else {
              VLOG(1) << "RPCForward: INGRESS response "
                      << "| service: " << rpc->get_service()
                      << "| id: " << rpc->get_id_string();
            }
          }

        } else {
          drops++;
        }

        // submit the response
        if (rpc->is_error()) {
          if (rpc->http() == HTTP::HTTP1) {
            conn->submit_error_response(std::move(rpc));
          } else {
            conn->submit_error_response(rpc);
            rpc_mapper.remove_rpc(type, std::move(rpc));
          }
        } else {
          conn->submit_response(std::move(rpc));
        }
        write_http(conn);
        VLOG(3) << "Submitted response on stream " << ds_stream_id;

      } catch (const std::out_of_range &e) {
        dump_entire_state();
        LOG(FATAL) << "No connection found for fd: " << ds_fd;
      } catch (const std::exception &e) {
        LOG(FATAL) << "Error in routing response: " << e.what()
                   << " type: " << type_to_str(type)
                   << " direction: " << direction_to_str(direction)
                   << " stream_id: " << src_stream_id << " fd: " << src_fd;
      }
    }
  }

  VLOG(3) << "Finished forwarding on type " << type_to_str(type)
          << " and direction " << direction_to_str(direction);
}

void State::remove_connection(std::shared_ptr<HTTPConnection> conn) {
  LOG(FATAL) << "Removing connection for upstream is not implemented. host: "
             << conn->get_host();
  // pools.at(conn.type).remove_connection(conn.get_fd());
}

void State::new_rpcs() {
  if (config.is_ingress) {
    ingress_requests();
    return;
  }
  size_t size =
      rpc_queue.size(ConnectionType::EGRESS, ConnectionDirection::DOWNSTREAM);
  for (size_t i = 0; i < size; i++) {
    auto [ds_fd, ds_stream_id] = rpc_queue.dequeue(
        ConnectionType::EGRESS, ConnectionDirection::DOWNSTREAM);
    auto rpc =
        rpc_mapper.get_ds_rpc(ConnectionType::EGRESS, ds_stream_id, ds_fd);
    rpc_mapper.register_id_map(rpc, ConnectionType::EGRESS);
    auto &parent = rpc_mapper.get_ingress_rpc(rpc->get_local_id());
    core.on_new_rpc({rpc->get_local_id(), core.ep(parent->get_service()),
                     core.route(rpc->get_service()),
                     (uint8_t)rpc->get_priority(), rpc->deadline,
                     rpc->req_rcv_time},
                    std::chrono::steady_clock::now(), acts);
    apply();
  }
}

void State::ingress_requests() {
  size_t size =
      rpc_queue.size(ConnectionType::EGRESS, ConnectionDirection::DOWNSTREAM);
  if (size == 0) {
    return;
  }
  for (size_t i = 0; i < size; i++) {
    auto [ds_fd, ds_stream_id] = rpc_queue.dequeue(
        ConnectionType::EGRESS, ConnectionDirection::DOWNSTREAM);
    auto rpc =
        rpc_mapper.get_ds_rpc(ConnectionType::EGRESS, ds_stream_id, ds_fd);
    ingress.add_headers(rpc); // mints the local id the core queues
    if (core.on_ingress_request(rpc->get_local_id(), rpc->req_rcv_time,
                                std::chrono::steady_clock::now(), acts)) {
      ingress.push(rpc);
      apply();
    } else {
      ingress.drop_rpc(std::move(rpc));
    }
  }
  // send the 503s
  forward(ConnectionType::EGRESS, ConnectionDirection::UPSTREAM);
}

void State::send_sub_request(std::shared_ptr<RPCMessage> rpc,
                             ReplicaIndex replica) {
  auto &service = rpc->get_service();
  auto conn = route_request(ConnectionType::EGRESS, rpc->get_ds_stream_id(),
                            rpc->get_ds_fd(), replica);
  forward_request(conn, rpc);

  VLOG(1) << "RPCForward: EGRESS request. "
          << "| service: " << service << "| id: " << rpc->get_id_string();
}

void State::dump_entire_state() {
  LOG(INFO) << "Dumping entire state:";
  LOG(INFO) << "ingress_service: " << ingress_service;
  LOG(INFO) << "RLP State:";
  LOG(INFO) << "--- Ingress Queue Sizes (ingress) ---";
  LOG(INFO) << "  " << ingress.size();
  LOG(INFO) << "--- RPC Queue Sizes (rpc_queue) ---";
  for (const auto &type : {ConnectionType::INGRESS, ConnectionType::EGRESS}) {
    for (const auto &direction :
         {ConnectionDirection::UPSTREAM, ConnectionDirection::DOWNSTREAM}) {
      LOG(INFO) << "  " << type_to_str(type) << " "
                << direction_to_str(direction) << ": "
                << rpc_queue.size(type, direction);
    }
  }
  LOG(INFO) << "---  Drops (drops) ---" << drops;
}

void State::apply() {
  // The sub-request goes out before any grants or returns, as it always has.
  if (acts.release) {
    const auto &r = *acts.release;
    send_sub_request(config.is_ingress ? ingress.pop(r.id)
                                       : rpc_mapper.get_egress_rpc(r.id),
                     r.replica);
  }
  for (const auto &d : acts.sent()) {
    auto buffer = buffer_manager.get_udp_buffer();
    if (buffer->data.size() < d.len) {
      LOG(FATAL) << "UDP buffer too small for a " << (int)d.len
                 << "-byte datagram";
    }
    std::copy_n(d.bytes.begin(), d.len, buffer->data.begin());
    buffer->set_filled(d.len);
    ring.prepare_sendmsg_with_serveraddr(sockfd, std::move(buffer),
                                         buffer_manager.get_user_data(),
                                         d.addr);
  }
  acts.clear();
}

void State::dispatch_rlp_recv(const std::unique_ptr<Buffer> &buf) {
  // Requests, returns and grants; the core validates and rejects the rest.
  core.on_datagram(buf->data.data(), buf->get_filled(), buf->get_addr(),
                   std::chrono::steady_clock::now(), acts);
  apply();
}
