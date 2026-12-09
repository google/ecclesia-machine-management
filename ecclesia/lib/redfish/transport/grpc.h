/*
 * Copyright 2022 Google LLC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef ECCLESIA_LIB_REDFISH_TRANSPORT_GRPC_H_
#define ECCLESIA_LIB_REDFISH_TRANSPORT_GRPC_H_

#include <memory>
#include <optional>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "ecclesia/lib/redfish/transport/interface.h"
#include "ecclesia/lib/time/clock.h"
#include "grpcpp/channel.h"
#include "grpcpp/security/credentials.h"

namespace ecclesia {

struct GrpcTransportParams {
  // Clock used for all operations.
  const Clock* clock = Clock::RealClock();
  // Timeout used for all operations.
  absl::Duration timeout = absl::Seconds(40);
  // Timeout used to wait for channel to be connected.
  std::optional<absl::Duration> wait_for_connected_timeout = std::nullopt;
  // bmcweb specific header to force a fresh payload, from the bmcweb cache
  absl::Duration max_age = absl::InfiniteDuration();
  // If true, utilizes non-blocking asynchronous gRPC calls on Gloop fibers.
};

absl::StatusOr<std::unique_ptr<RedfishTransport>> CreateGrpcRedfishTransport(
    absl::string_view endpoint, const GrpcTransportParams& params,
    const std::shared_ptr<grpc::ChannelCredentials>& creds);

// Creates a transport over `channel`, for callers that need to control how the
// channel is created, such as its arguments or the address it dials.
// `endpoint` is not dialed. It only names the server in each request, in the
// same formats as the overload above, e.g. "dns:///bmc.example.com:443".
// If `params.wait_for_connected_timeout` is set, waits for `channel` to become
// connected before returning.
absl::StatusOr<std::unique_ptr<RedfishTransport>> CreateGrpcRedfishTransport(
    std::shared_ptr<grpc::Channel> channel, absl::string_view endpoint,
    const GrpcTransportParams& params);

}  // namespace ecclesia

#endif  // ECCLESIA_LIB_REDFISH_TRANSPORT_GRPC_H_
