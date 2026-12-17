/*
 * Copyright 2021 Google LLC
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

#include "ecclesia/lib/redfish/transport/http.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <variant>

#include "absl/base/attributes.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/functional/bind_front.h"
#include "absl/memory/memory.h"
#include "absl/meta/type_traits.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/cord.h"
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "ecclesia/lib/http/client.h"
#include "ecclesia/lib/redfish/interface.h"
#include "ecclesia/lib/redfish/property_definitions.h"
#include "ecclesia/lib/redfish/transport/interface.h"
#include "ecclesia/lib/redfish/utils.h"
#include "ecclesia/lib/status/macros.h"
#include "single_include/nlohmann/json.hpp"

namespace ecclesia {
namespace {

// Use a dummy endpoint so that the URI stays valid, as required by cURL:
// https://github.com/curl/curl/issues/936
constexpr absl::string_view kUdsDummyEndpoint = "dummy";

// Headers used for session authentication, as defined in the Redfish spec.
constexpr absl::string_view kXAuthToken = "X-Auth-Token";
constexpr absl::string_view kLocation = "Location";

constexpr size_t kMaxErrorTargetPreview = 128;

// Consumes one dot token ("." or case-insensitive "%2e") from the front of
// `segment`, matching libcurl's dot-segment parser in urlapi.c without
// performing general percent-decoding.
bool ConsumeDotToken(absl::string_view& segment) {
  return absl::ConsumePrefix(&segment, ".") ||
         absl::ConsumePrefix(&segment, "%2e") ||
         absl::ConsumePrefix(&segment, "%2E");
}

// Returns true if `segment` is a "." or ".." path segment (including "%2e"
// encodings). Segments with three or more dots (such as "...") or embedded
// dots (such as "BMC.Embedded.1") return false.
bool IsDotSegment(absl::string_view segment) {
  if (!ConsumeDotToken(segment)) {
    return false;
  }
  if (segment.empty()) {
    return true;
  }
  return ConsumeDotToken(segment) && segment.empty();
}

// Returns true if `ch` is disallowed in an HTTP `origin-form` Redfish request
// target:
//   - RFC 9112 Section 3.2.1 (`origin-form = absolute-path [ "?" query ]`) and
//     RFC 3986 Sections 2 and 3.3 forbid C0 control bytes (0x00-0x1F), ASCII
//     space (0x20), DEL (0x7F), and '#' (fragments are excluded from
//     `origin-form`).
//   - DMTF Redfish Specification DSP0266 v1.25.0 Section 6.1 forbids '\\'.
// This intentionally checks only the subset above: other bytes excluded by
// those documents (such as '~', '%', or non-ASCII bytes) remain accepted
// because deployed Redfish implementations emit them in resource URIs.
bool IsDisallowedOriginTargetByte(unsigned char ch) {
  return ch <= 0x20 || ch == 0x7f || ch == '\\' || ch == '#';
}

// Validates that `request_target` (after any `#fragment` has been removed) is a
// safe HTTP `origin-form` target (`absolute-path [ "?" query ]`) for a
// single-endpoint Redfish service per RFC 9112 Section 3.2.1 and DMTF Redfish
// Specification DSP0266 v1.25.0 Section 6.1:
//   - Starts with a single '/' (rejecting empty targets, rootless paths, and
//     network-path "//authority/..." references).
//   - Contains no disallowed bytes (`IsDisallowedOriginTargetByte`).
//   - Contains no "." or ".." dot-segments (literal or "%2e"-encoded) in the
//     path component before '?'.
bool IsValidOriginRequestTarget(absl::string_view request_target) {
  if (request_target.empty() || request_target[0] != '/') {
    return false;
  }
  if (request_target.size() >= 2 && request_target[1] == '/') {
    return false;
  }
  if (std::any_of(request_target.begin(), request_target.end(),
                  IsDisallowedOriginTargetByte)) {
    return false;
  }
  absl::string_view path_part =
      request_target.substr(0, request_target.find('?'));
  const auto segments = absl::StrSplit(path_part.substr(1), '/');
  return !std::any_of(segments.begin(), segments.end(), IsDotSegment);
}

// Strips any `#fragment` from `path` (fragments are client-local sub-resource
// pointers and are never transmitted in HTTP request-targets) and validates the
// remaining origin-form request target. The returned view points into `path`.
absl::StatusOr<absl::string_view> ExtractOriginRequestTarget(
    absl::string_view path ABSL_ATTRIBUTE_LIFETIME_BOUND) {
  absl::string_view request_target = path.substr(0, path.find('#'));
  if (!IsValidOriginRequestTarget(request_target)) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Redfish request target is not a valid origin-form path: \"",
        absl::CHexEscape(path.substr(0, kMaxErrorTargetPreview)), "\""));
  }
  return request_target;
}

// Returns `status` with `target` appended to its message, keeping its code and
// payloads.
absl::Status AppendTarget(const absl::Status& status,
                          absl::string_view target) {
  std::string message = status.message().empty()
                            ? absl::StrCat("(", target, ")")
                            : absl::StrCat(status.message(), " (", target, ")");
  absl::Status annotated(status.code(), message);
  status.ForEachPayload(
      [&annotated](absl::string_view type_url, const absl::Cord& payload) {
        annotated.SetPayload(type_url, payload);
      });
  return annotated;
}

// Generic helper function for all REST operations.
// If `request` failed validation, returns its error status without invoking
// `rest_func`. Otherwise invokes `rest_func` and converts the response. If
// `rest_func` fails, `target_description` is appended to its error.
template <typename RestOp>
absl::StatusOr<RedfishTransport::Result> RestHelper(
    absl::StatusOr<std::unique_ptr<HttpClient::HttpRequest>> request,
    RestOp rest_func, absl::string_view target_description,
    const HttpHeaderCondition& header_for_json) {
  ECCLESIA_ASSIGN_OR_RETURN(
      std::unique_ptr<HttpClient::HttpRequest> http_request,
      std::move(request));
  absl::StatusOr<HttpClient::HttpResponse> resp =
      rest_func(std::move(http_request));
  if (!resp.ok()) {
    return AppendTarget(resp.status(), target_description);
  }
  RedfishTransport::Result result;
  result.code = resp->code;
  result.headers = std::move(resp->headers);
  // Determine whether to represent the body as JSON or bytes based on the
  // conditions of headers. If there are any headers meeting the specific
  // condition, set the body as JSON. Otherwise, set the body as the bytes.
  auto header_iter = result.headers.find(header_for_json.header_key);
  if (header_iter != result.headers.end() &&
      header_for_json.matched_values.contains(header_iter->second)) {
    result.body = resp->GetBodyJson();
  } else {
    result.body = GetBytesFromString(resp->body);
  }

  return result;
}

// Helper function for retrieving the POST target to the SessionService.
// The Redfish Spec suggests 2 options:
// 1. via the @odata.id reference in Links.Sessions
// 2. via SessionService.Sessions
absl::StatusOr<std::string> GetSessionServicePostTarget(
    const nlohmann::json& root) {
  // Try reading Links.Session
  auto links_itr = root.find(kRfPropertyLinks);
  if (links_itr != root.end()) {
    auto session_itr = links_itr->find(kRfPropertySessions);
    if (session_itr != links_itr->end()) {
      auto odata_id = session_itr->find(PropertyOdataId::Name);
      if (odata_id != session_itr->end() && odata_id->is_string()) {
        std::string uri = odata_id->get<std::string>();
        absl::StatusOr<absl::string_view> target =
            ExtractOriginRequestTarget(uri);
        if (!target.ok()) {
          return absl::InvalidArgumentError("Invalid Session URI target.");
        }
        return std::string(*target);
      }
    }
  }

  // Try reading SessionService Collection.
  auto service_itr = root.find(kRfPropertySessionService);
  if (service_itr != root.end()) {
    auto odata_id = service_itr->find(PropertyOdataId::Name);
    if (odata_id != service_itr->end() && odata_id->is_string()) {
      std::string service_uri = odata_id->get<std::string>();
      if (absl::StrContains(service_uri, '?') ||
          !IsValidOriginRequestTarget(service_uri)) {
        return absl::InvalidArgumentError("Invalid SessionService URI target.");
      }
      return absl::StrCat(absl::StripSuffix(service_uri, "/"), "/",
                          kRfPropertySessions);
    }
  }

  return absl::NotFoundError("No Session URI target found.");
}

}  // namespace

HttpRedfishTransport::~HttpRedfishTransport() {
  absl::MutexLock mu(&mutex_);
  EndCurrentSession();
}

void HttpRedfishTransport::EndCurrentSession() {
  if (!session_auth_uri_.empty()) {
    LockedDelete(session_auth_uri_, "").IgnoreError();
  }
  session_auth_uri_.clear();
  x_auth_token_.clear();
}

absl::Status HttpRedfishTransport::DoSessionAuth(std::string username,
                                                 std::string password) {
  absl::MutexLock mu(&mutex_);
  EndCurrentSession();
  session_username_ = std::move(username);
  session_password_ = std::move(password);
  return LockedDoSessionAuth();
}

absl::Status HttpRedfishTransport::LockedDoSessionAuth() {
  if (session_username_.empty() && session_password_.empty()) {
    return absl::OkStatus();
  }
  ECCLESIA_ASSIGN_OR_RETURN(Result root, LockedGet(GetRootUri()));
  if (!std::holds_alternative<nlohmann::json>(root.body)) {
    return absl::InternalError("Result from the root URI is not JSON");
  }
  ECCLESIA_ASSIGN_OR_RETURN(
      std::string post_uri,
      GetSessionServicePostTarget(std::get<nlohmann::json>(root.body)));

  nlohmann::json session_post_payload;
  session_post_payload[PropertyUserName::Name] = session_username_;
  session_post_payload[PropertyPassword::Name] = session_password_;
  absl::StatusOr<Result> session_post =
      LockedPost(post_uri, session_post_payload.dump());
  if (!session_post.ok()) {
    return absl::InternalError(absl::StrCat("Could not establish session: ",
                                            session_post.status().message()));
  }
  auto token = session_post->headers.find(kXAuthToken);
  if (token == session_post->headers.end()) {
    return absl::InternalError("No X-Auth-Token returned for POST.");
  }
  auto session_uri = session_post->headers.find(kLocation);
  if (session_uri == session_post->headers.end()) {
    return absl::InternalError("No session URI returned for POST.");
  }
  absl::StatusOr<absl::string_view> target =
      ExtractOriginRequestTarget(session_uri->second);
  if (!target.ok()) {
    return absl::InternalError(absl::StrCat(
        "Invalid session URI returned for POST: ", target.status().message()));
  }
  session_auth_uri_ = std::string(*target);
  x_auth_token_ = std::move(token->second);

  return absl::OkStatus();
}

absl::StatusOr<std::unique_ptr<HttpClient::HttpRequest>>
HttpRedfishTransport::MakeRequest(const TcpTarget& target,
                                  absl::string_view path,
                                  absl::string_view data) {
  ECCLESIA_ASSIGN_OR_RETURN(absl::string_view request_target,
                            ExtractOriginRequestTarget(path));
  auto request = std::make_unique<HttpClient::HttpRequest>();
  request->uri = absl::StrCat(target.endpoint, request_target);
  request->body = std::string(data);
  if (!x_auth_token_.empty()) {
    request->headers[kXAuthToken] = x_auth_token_;
  }
  return request;
}

absl::StatusOr<std::unique_ptr<HttpClient::HttpRequest>>
HttpRedfishTransport::MakeRequest(const UdsTarget& target,
                                  absl::string_view path,
                                  absl::string_view data) {
  ECCLESIA_ASSIGN_OR_RETURN(absl::string_view request_target,
                            ExtractOriginRequestTarget(path));
  auto request = std::make_unique<HttpClient::HttpRequest>();
  request->uri = absl::StrCat(kUdsDummyEndpoint, request_target);
  request->body = std::string(data);
  request->unix_socket_path = target.path;
  if (!x_auth_token_.empty()) {
    request->headers[kXAuthToken] = x_auth_token_;
  }
  return request;
}

std::string HttpRedfishTransport::DescribeTarget(const TcpTarget& target) {
  // Hostnames cannot contain '@', so an endpoint with one holds credentials
  // that were put there by mistake. Keep them out of error messages.
  if (absl::StrContains(target.endpoint, '@')) {
    return "endpoint: <redacted>";
  }
  return absl::StrCat("endpoint: ", target.endpoint);
}

std::string HttpRedfishTransport::DescribeTarget(const UdsTarget& target) {
  return absl::StrCat("unix socket: ", target.path);
}

HttpRedfishTransport::HttpRedfishTransport(
    std::unique_ptr<HttpClient> client,
    std::variant<TcpTarget, UdsTarget> target,
    HttpHeaderCondition header_for_json)
    : client_(std::move(client)),
      target_description_(
          std::visit([](const auto& t) { return DescribeTarget(t); }, target)),
      target_(std::move(target)),
      header_for_json_payload_(std::move(header_for_json)) {}

std::unique_ptr<HttpRedfishTransport> HttpRedfishTransport::MakeNetwork(
    std::unique_ptr<HttpClient> client, std::string endpoint,
    HttpHeaderCondition header_for_json) {
  return absl::WrapUnique(new HttpRedfishTransport(
      std::move(client), TcpTarget{std::move(endpoint)},
      std::move(header_for_json)));
}

std::unique_ptr<HttpRedfishTransport> HttpRedfishTransport::MakeUds(
    std::unique_ptr<HttpClient> client, std::string unix_domain_socket,
    HttpHeaderCondition header_for_json) {
  return absl::WrapUnique(new HttpRedfishTransport(
      std::move(client), UdsTarget{std::string(std::move(unix_domain_socket))},
      std::move(header_for_json)));
}

absl::string_view HttpRedfishTransport::GetRootUri() {
  return RedfishInterface::ServiceRootToUri(ServiceRootUri::kRedfish);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Get(
    absl::string_view path) {
  absl::MutexLock mu(&mutex_);
  return LockedGet(path);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Get(
    absl::string_view path, absl::Duration timeout) {
  return absl::UnimplementedError(
      "GETs with timeout are currently only supported from "
      "GrpcRedfishTransport based "
      "transports");
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::LockedGet(
    absl::string_view path) {
  return RestHelper(std::visit([&](const auto& t) ABSL_SHARED_LOCKS_REQUIRED(
                                   mutex_) { return MakeRequest(t, path, ""); },
                               target_),
                    absl::bind_front(&HttpClient::Get, client_.get()),
                    target_description_, header_for_json_payload_);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Post(
    absl::string_view path, absl::string_view data) {
  absl::MutexLock mu(&mutex_);
  return LockedPost(path, data);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::LockedPost(
    absl::string_view path, absl::string_view data) {
  return RestHelper(
      std::visit([&](const auto& t) ABSL_SHARED_LOCKS_REQUIRED(
                     mutex_) { return MakeRequest(t, path, data); },
                 target_),
      absl::bind_front(&HttpClient::Post, client_.get()), target_description_,
      header_for_json_payload_);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Patch(
    absl::string_view path, absl::string_view data) {
  absl::MutexLock mu(&mutex_);
  return LockedPatch(path, data);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::LockedPatch(
    absl::string_view path, absl::string_view data) {
  return RestHelper(
      std::visit([&](const auto& t) ABSL_SHARED_LOCKS_REQUIRED(
                     mutex_) { return MakeRequest(t, path, data); },
                 target_),
      absl::bind_front(&HttpClient::Patch, client_.get()), target_description_,
      header_for_json_payload_);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Delete(
    absl::string_view path, absl::string_view data) {
  absl::MutexLock mu(&mutex_);
  return LockedDelete(path, data);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::LockedDelete(
    absl::string_view path, absl::string_view data) {
  return RestHelper(
      std::visit([&](const auto& t) ABSL_SHARED_LOCKS_REQUIRED(
                     mutex_) { return MakeRequest(t, path, data); },
                 target_),
      absl::bind_front(&HttpClient::Delete, client_.get()), target_description_,
      header_for_json_payload_);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::Put(
    absl::string_view path, absl::string_view data) {
  absl::MutexLock mu(&mutex_);
  return LockedPut(path, data);
}

absl::StatusOr<RedfishTransport::Result> HttpRedfishTransport::LockedPut(
    absl::string_view path, absl::string_view data) {
  return RestHelper(
      std::visit([this, path, data](const auto& t) ABSL_SHARED_LOCKS_REQUIRED(
                     mutex_) { return MakeRequest(t, path, data); },
                 target_),
      absl::bind_front(&HttpClient::Put, client_.get()), target_description_,
      header_for_json_payload_);
}

}  // namespace ecclesia
