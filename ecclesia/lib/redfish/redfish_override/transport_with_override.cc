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

#include "ecclesia/lib/redfish/redfish_override/transport_with_override.h"

#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/call_once.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "ecclesia/lib/redfish/proto/redfish_v1.grpc.pb.h"
#include "ecclesia/lib/redfish/proto/redfish_v1.pb.h"
#include "ecclesia/lib/redfish/proto/redfish_v1_grpc_include.h"
#include "ecclesia/lib/redfish/redfish_override/rf_override.pb.h"
#include "ecclesia/lib/redfish/transport/grpc.h"
#include "ecclesia/lib/redfish/transport/interface.h"
#include "ecclesia/lib/redfish/transport/struct_proto_conversion.h"
#include "ecclesia/lib/status/rpc.h"
#include "grpc/grpc_security_constants.h"
#include "grpcpp/client_context.h"
#include "grpcpp/create_channel.h"
#include "grpcpp/security/auth_context.h"
#include "grpcpp/security/credentials.h"
#include "grpcpp/support/config.h"
#include "grpcpp/support/status.h"
#include "grpcpp/support/string_ref.h"
#include "single_include/nlohmann/json.hpp"
#include "google/protobuf/message.h"
#include "google/protobuf/text_format.h"
#include "re2/re2.h"

namespace ecclesia {
namespace {

using OverrideValue = OverrideField::OverrideValue;
using IndividualObjectIdentifier = ObjectIdentifier::IndividualObjectIdentifier;

constexpr absl::string_view kTargetKey = "target";
constexpr absl::string_view kResourceKey = "redfish-resource";

class GrpcCredentialsForOverride : public grpc::MetadataCredentialsPlugin {
 public:
  explicit GrpcCredentialsForOverride(absl::string_view target_fqdn)
      : target_fqdn_(target_fqdn) {}
  // Sends out the target server and the Redfish resource as part of
  // gRPC credentials.
  grpc::Status GetMetadata(
      grpc::string_ref /*service_url*/, grpc::string_ref /*method_name*/,
      const grpc::AuthContext& /*channel_auth_context*/,
      std::multimap<grpc::string, grpc::string>* metadata) override {
    metadata->insert(std::make_pair(kTargetKey, target_fqdn_));
    metadata->insert(std::make_pair(kResourceKey, "/redfish/v1"));
    return grpc::Status::OK;
  }

 private:
  std::string target_fqdn_;
};

absl::Status GetBinaryProto(absl::string_view path, google::protobuf::Message* message) {
  std::ifstream ifs((std::string(path)));
  if (!ifs) {
    return absl::InvalidArgumentError(
        absl::StrCat("File doesn't exist: ", path));
  }
  if (auto parse_status = message->ParseFromIstream(&ifs); !parse_status) {
    return absl::InvalidArgumentError(
        absl::StrCat("Parse binary file to proto failed: ", path));
  }
  return absl::OkStatus();
}

absl::Status JsonReplace(nlohmann::json& json,
                         const OverrideValue& override_value,
                         RedfishTransport* transport) {
  if (override_value.has_value()) {
    nlohmann::json replace_json = ValueToJson(override_value.value());
    if (json.type() != replace_json.type()) {
      return absl::InvalidArgumentError(
          "Value type is different from original type");
    }
    json = replace_json;
    return absl::OkStatus();
  }
  if (override_value.has_override_by_reading()) {
    return absl::UnimplementedError("To be implemented");
  }
  return absl::InvalidArgumentError("Replace Json not found.");
}

absl::Status JsonAdd(nlohmann::json& json,
                     const IndividualObjectIdentifier& object_identifier,
                     const OverrideValue& override_value,
                     RedfishTransport* transport) {
  nlohmann::json add_json;
  if (override_value.has_value()) {
    add_json = ValueToJson(override_value.value());
  } else if (override_value.has_override_by_reading()) {
    return absl::UnimplementedError("To be implemented");
  } else {
    return absl::InvalidArgumentError("Added Json not found.");
  }
  if (object_identifier.has_field_name()) {
    if (json.find(object_identifier.field_name()) != json.end()) {
      if (json[object_identifier.field_name()].is_array()) {
        json[object_identifier.field_name()].push_back(add_json);
        return absl::OkStatus();
      }
      return absl::InvalidArgumentError("Json field already exist.");
    }
    json[object_identifier.field_name()] = add_json;
    return absl::OkStatus();
  }
  if (object_identifier.has_array_field()) {
    return absl::InvalidArgumentError(
        "Please specify a field before adding inside an array type "
        "json");
  }
  if (object_identifier.has_array_idx()) {
    if (!json.is_array()) {
      return absl::InvalidArgumentError("Json is not an array type");
    }
    if (object_identifier.array_idx() >= json.size()) {
      return absl::InvalidArgumentError("index is out of array range");
    }
    if (!json[object_identifier.array_idx()].is_array()) {
      return absl::InvalidArgumentError(
          "Please specify a field before adding inside an array type "
          "json");
    }
    json[object_identifier.array_idx()].push_back(add_json);
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError("Added Json not found.");
}

absl::Status JsonClear(nlohmann::json& json,
                       const IndividualObjectIdentifier& object_identifier) {
  if (object_identifier.has_field_name()) {
    // Both checks are load bearing. nlohmann::basic_json::erase only validates
    // that the iterator belongs to this object, so an end() iterator is
    // forwarded straight to std::map::erase, which is undefined behavior.
    if (!json.is_object()) {
      return absl::InvalidArgumentError("Json is not an object type");
    }
    auto field = json.find(object_identifier.field_name());
    if (field == json.end()) {
      return absl::NotFoundError("Cleared Json field not found.");
    }
    json.erase(field);
    return absl::OkStatus();
  }
  if (object_identifier.has_array_field()) {
    if (!json.is_array()) {
      return absl::InvalidArgumentError("Json is not an array type");
    }
    for (int i = 0; i < json.size(); i++) {
      if (json[i].contains(object_identifier.array_field().field_name()) &&
          json[i][object_identifier.array_field().field_name()] ==
              ValueToJson(object_identifier.array_field().value())) {
        json.erase(i);
        return absl::OkStatus();
      }
    }
  } else if (object_identifier.has_array_idx()) {
    if (!json.is_array()) {
      return absl::InvalidArgumentError("Json is not an array type");
    }
    if (object_identifier.array_idx() >= json.size()) {
      return absl::InvalidArgumentError("index is out of array range");
    }
    json.erase(object_identifier.array_idx());
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError("Cleared Json not found.");
}

// Recursively find the target sub-JSON object in a JSON object till, then call
// the action functions (JsonReplace, JsonAdd, JsonClear). The idx is the index
// to do recursive find with object_identifier
absl::Status FindObjectAndAct(nlohmann::json& json,
                              const ObjectIdentifier& object_identifier,
                              int idx, const OverrideValue& override_value,
                              ecclesia::RedfishTransport* transport,
                              OverrideField::ActionCase action) {
  if (action == OverrideField::ActionCase::kActionReplace &&
      idx == object_identifier.individual_object_identifier_size()) {
    return JsonReplace(json, override_value, transport);
  }
  if (action == OverrideField::ActionCase::kActionAdd &&
      idx == object_identifier.individual_object_identifier_size() - 1) {
    return JsonAdd(json,
                   object_identifier.individual_object_identifier().Get(idx),
                   override_value, transport);
  }
  if (action == OverrideField::ActionCase::kActionClear &&
      idx == object_identifier.individual_object_identifier_size() - 1) {
    return JsonClear(json,
                     object_identifier.individual_object_identifier().Get(idx));
  }
  if (object_identifier.individual_object_identifier()
          .Get(idx)
          .has_field_name()) {
    if (json.find(object_identifier.individual_object_identifier()
                      .Get(idx)
                      .field_name()) != json.end()) {
      return FindObjectAndAct(
          json[object_identifier.individual_object_identifier()
                   .Get(idx)
                   .field_name()],
          object_identifier, idx + 1, override_value, transport, action);
    }
  } else if (object_identifier.individual_object_identifier()
                 .Get(idx)
                 .has_array_field()) {
    if (!json.is_array()) {
      return absl::InvalidArgumentError("Json is not an array type");
    }
    for (auto& iter : json) {
      if (iter.contains(object_identifier.individual_object_identifier()
                            .Get(idx)
                            .array_field()
                            .field_name()) &&
          iter[object_identifier.individual_object_identifier()
                   .Get(idx)
                   .array_field()
                   .field_name()] ==
              ValueToJson(object_identifier.individual_object_identifier()
                              .Get(idx)
                              .array_field()
                              .value())) {
        return FindObjectAndAct(iter, object_identifier, idx + 1,
                                override_value, transport, action);
      }
    }
  } else if (object_identifier.individual_object_identifier()
                 .Get(idx)
                 .has_array_idx()) {
    if (!json.is_array()) {
      return absl::InvalidArgumentError("Json is not an array type");
    }
    if (object_identifier.individual_object_identifier().Get(idx).array_idx() >=
        json.size()) {
      return absl::InvalidArgumentError("index is out of array range");
    }
    return FindObjectAndAct(
        json[object_identifier.individual_object_identifier()
                 .Get(idx)
                 .array_idx()],
        object_identifier, idx + 1, override_value, transport, action);
  }
  return absl::InvalidArgumentError("Required Json not found.");
}
// Updating the result by the specific OverrideField
absl::Status ResultUpdateHelper(const OverrideField& field,
                                nlohmann::json& json,
                                RedfishTransport* transport) {
  switch (field.Action_case()) {
    case OverrideField::kActionReplace: {
      auto result_check =
          FindObjectAndAct(json, field.action_replace().object_identifier(), 0,
                           field.action_replace().override_value(), transport,
                           OverrideField::ActionCase::kActionReplace);
      if (!result_check.ok()) {
        return result_check;
      }
      break;
    }
    case OverrideField::kActionAdd: {
      auto result_check =
          FindObjectAndAct(json, field.action_add().object_identifier(), 0,
                           field.action_add().override_value(), transport,
                           OverrideField::ActionCase::kActionAdd);
      if (!result_check.ok()) {
        return result_check;
      }
      break;
    }
    case OverrideField::kActionClear: {
      // ActionClear carries no OverrideValue, and FindObjectAndAct ignores
      // it for this action.
      auto result_check = FindObjectAndAct(
          json, field.action_clear().object_identifier(), 0,
          OverrideValue::default_instance(), transport,
          OverrideField::ActionCase::kActionClear);
      if (!result_check.ok()) {
        return result_check;
      }
      break;
    }
    default:
      return absl::InvalidArgumentError("No action specified");
  }
  return absl::OkStatus();
}

absl::Status ResultExpandUpdateHelper(
    const OverridePolicy& override_policy,
    absl::Span<
        const std::pair<std::unique_ptr<RE2>, OverridePolicy::OverrideContent>>
        re2_and_override_context,
    nlohmann::json* json, RedfishTransport* transport,
    absl::flat_hash_set<nlohmann::json*>& visited_json) {
  if (visited_json.contains(json)) {
    return absl::OkStatus();
  }
  visited_json.insert(json);
  // If Json size equals 1, it either means that it is a Redfish object with
  // odata.id or a value, skipping these kind of json result.
  if (json->size() == 1) {
    return absl::OkStatus();
  }
  // Only check overrides when json object includes odata.id, which is a
  // complete Redfish object.
  if (json->contains("@odata.id")) {
    std::string checked_path = json->at("@odata.id");
    auto iter = override_policy.override_content_map_uri().find(checked_path);
    if (iter != override_policy.override_content_map_uri().end()) {
      for (const auto& field : iter->second.override_field()) {
        if (field.has_apply_condition() &&
            field.apply_condition().is_expand()) {
          continue;
        }
        auto update_status = ResultUpdateHelper(field, *json, transport);
        if (!update_status.ok()) {
          DLOG(WARNING) << absl::StrFormat(
              "Failed to perform override to uri: %s, failure: %s.",
              checked_path, update_status.message());
        }
      }
    }
    for (const auto& [uri_re2, override_content] : re2_and_override_context) {
      if (!RE2::FullMatch(checked_path, *uri_re2)) {
        continue;
      }
      for (const auto& field : override_content.override_field()) {
        auto update_status = ResultUpdateHelper(field, *json, transport);
        if (!update_status.ok()) {
          DLOG(WARNING) << absl::StrFormat(
              "Failed to perform override to uri: %s, failure: %s.",
              checked_path, update_status.message());
        }
      }
    }
  }

  for (nlohmann::json& subjson : *json) {
    if (absl::Status status =
            ResultExpandUpdateHelper(override_policy, re2_and_override_context,
                                     &subjson, transport, visited_json);
        !status.ok()) {
      return absl::InternalError(
          absl::StrCat("Applying expand failed: ", status.message()));
    }
  }
  return absl::OkStatus();
}
}  // namespace

absl::StatusOr<OverridePolicy> TryGetOverridePolicy(
    absl::string_view policy_file_path) {
  OverridePolicy policy;
  absl::Status read_policy = GetBinaryProto(policy_file_path, &policy);
  if (!read_policy.ok()) {
    return absl::FailedPreconditionError(
        absl::StrCat("Read policy file failed: ", read_policy.message()));
  }
  return policy;
}

absl::StatusOr<OverridePolicy> TryGetOverridePolicy(
    absl::string_view hostname, std::optional<int> port,
    const std::shared_ptr<grpc::ChannelCredentials>& creds) {
  OverridePolicy policy;
  std::string service_address(port.has_value()
                                  ? absl::StrCat(hostname, ":", *port)
                                  : std::string(hostname));
  auto client =
      GrpcRedfishV1::NewStub(grpc::CreateChannel(service_address, creds));
  if (client == nullptr) {
    return absl::FailedPreconditionError("Override Stub creation failed");
  }
  grpc::ClientContext context;
  redfish::v1::GetOverridePolicyRequest request;
  redfish::v1::GetOverridePolicyResponse response;
  GrpcTransportParams params;

  context.set_deadline(
      absl::ToChronoTime(params.clock->Now() + params.timeout));
  context.set_credentials(grpc::experimental::MetadataCredentialsFromPlugin(
      std::unique_ptr<grpc::MetadataCredentialsPlugin>(
          std::make_unique<GrpcCredentialsForOverride>(service_address)),
      GRPC_SECURITY_NONE));

  auto status = client->GetOverridePolicy(&context, request, &response);
  if (!status.ok()) {
    // Preserve the gRPC status code so callers can distinguish a BMC without an
    // override policy (NOT_FOUND or UNIMPLEMENTED) from transient failures.
    return absl::Status(
        AsAbslStatus(status).code(),
        absl::StrCat("GetOverridePolicy failed: ", status.error_message()));
  }
  bool result = google::protobuf::TextFormat::ParseFromString(response.policy(), &policy);
  if (!result) {
    LOG(WARNING) << "Byte is unable to translate to proto "
                 << response.policy();
    return absl::InternalError(absl::StrCat(
        "Byte is unable to translate to proto ", response.policy()));
  }
  return policy;
}

OverridePolicy GetOverridePolicy(absl::string_view policy_file_path) {
  absl::StatusOr<OverridePolicy> policy =
      TryGetOverridePolicy(policy_file_path);
  if (!policy.ok()) {
    LOG_FIRST_N(WARNING, 20)
        << "Read policy file failed: " << policy.status().message();
    return OverridePolicy::default_instance();
  }
  return *std::move(policy);
}

OverridePolicy GetOverridePolicy(
    absl::string_view hostname, std::optional<int> port,
    const std::shared_ptr<grpc::ChannelCredentials>& creds) {
  absl::StatusOr<OverridePolicy> policy =
      TryGetOverridePolicy(hostname, port, creds);
  if (!policy.ok()) {
    LOG_FIRST_N(WARNING, 20) << "Remote fetching the policy file failed: "
                             << policy.status().message();
    return OverridePolicy::default_instance();
  }
  return *std::move(policy);
}

absl::StatusOr<RedfishTransport::Result>
RedfishTransportWithOverride::TryApplyingOverride(
    RedfishTransport::Result get_result) {
  if (!std::holds_alternative<nlohmann::json>(get_result.body)) {
    return get_result;
  }
  auto& json = std::get<nlohmann::json>(get_result.body);

  // If the override policy has not been initialized, try to fetch it fresh.
  if (!override_context_initialized_.HasBeenNotified()) {
    if (!TryInitializeOverridePolicy()) {
      LOG_EVERY_N(WARNING, 20)
          << "Unexpectedly unable to retrieve Redfish Override. "
             "Returning unedited Redfish response.";
      return get_result;
    }
  }

  // If the override context is valid, use it. Otherwise, use a default
  // instance. `HasBeenNotified` should always guarantee != nullptr, but we
  // check after `HasBeenNotified` just to be safe, further protecting against
  // the possibility of attempting to dereference a null pointer.
  bool is_initialized = override_context_initialized_.HasBeenNotified() &&
                        override_context_ != nullptr;

  const OverridePolicy& current_policy =
      is_initialized ? override_context_->policy
                     : OverridePolicy::default_instance();
  absl::Span<
      const std::pair<std::unique_ptr<RE2>, OverridePolicy::OverrideContent>>
      current_re2_and_content;
  if (is_initialized) {
    current_re2_and_content = override_context_->re2_and_content;
  }

  if (current_policy.override_content_map_uri().empty() &&
      current_re2_and_content.empty()) {
    return get_result;
  }

  absl::flat_hash_set<nlohmann::json*> visited_json;
  absl::Status status =
      ResultExpandUpdateHelper(current_policy, current_re2_and_content, &json,
                               redfish_transport_.get(), visited_json);
  if (!status.ok()) {
    LOG_FIRST_N(WARNING, 20) << "Override apply failed: " << status;
  }

  return get_result;
}

bool RedfishTransportWithOverride::TryInitializeOverridePolicy() {
  absl::StatusOr<OverridePolicy> override_policy = override_policy_cb_();
  if (override_policy.ok()) {
    SetOverridePolicyOnce(*std::move(override_policy));
    return true;
  }
  if (absl::IsNotFound(override_policy.status()) ||
      absl::IsUnimplemented(override_policy.status())) {
    LOG(INFO) << "No Redfish override policy available ("
              << override_policy.status() << "); caching empty policy.";
    SetOverridePolicyOnce(OverridePolicy::default_instance());
    return true;
  }
  return false;
}

void RedfishTransportWithOverride::SetOverridePolicyOnce(
    OverridePolicy new_policy) {
  // Should only be set once, so we use a `call_once` to enforce this.
  absl::call_once(
      override_initialized_once_flag_,
      [this, new_policy = std::move(new_policy)]() -> void {
        DLOG(INFO) << "Applying Redfish override: " << new_policy;

        auto new_ctx = std::make_unique<OverrideContext>();
        new_ctx->re2_and_content.reserve(
            new_policy.override_content_map_regex_size());

        for (const auto& [regex_str, override_content] :
             new_policy.override_content_map_regex()) {
          auto re2 = std::make_unique<RE2>(regex_str);
          if (!re2->ok()) {
            LOG(WARNING)
                << "Invalid regex provided in Redfish override policy: "
                << regex_str << " Error: " << re2->error();
            continue;
          }
          new_ctx->re2_and_content.push_back(
              std::make_pair(std::move(re2), override_content));
        }

        new_ctx->policy = std::move(new_policy);
        override_context_ = std::move(new_ctx);
        // Notify last to ensure `override_context_` is valid when
        // `HasBeenNotified` is checked.
        override_context_initialized_.Notify();
      });
}

absl::StatusOr<RedfishTransport::Result> RedfishTransportWithOverride::Get(
    absl::string_view path) {
  auto get_result = redfish_transport_->Get(path);
  if (!get_result.ok()) {
    return get_result;
  }
  return TryApplyingOverride(*std::move(get_result));
}

absl::StatusOr<RedfishTransport::Result> RedfishTransportWithOverride::Get(
    absl::string_view path, absl::Duration timeout) {
  auto get_result = redfish_transport_->Get(path, timeout);
  if (!get_result.ok()) {
    return get_result;
  }
  return TryApplyingOverride(*std::move(get_result));
}

}  // namespace ecclesia
