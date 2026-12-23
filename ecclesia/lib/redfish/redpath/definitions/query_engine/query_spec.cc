/*
 * Copyright 2024 Google LLC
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

#include "ecclesia/lib/redfish/redpath/definitions/query_engine/query_spec.h"

#include <optional>
#include <string>
#include <utility>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/time/time.h"
#include "ecclesia/lib/file/cc_embed_interface.h"
#include "ecclesia/lib/redfish/redpath/definitions/query_engine/query_spec.pb.h"
#include "ecclesia/lib/status/macros.h"
#include "ecclesia/lib/time/proto.h"
#include "google/protobuf/text_format.h"

namespace ecclesia {

absl::StatusOr<QuerySpec> QuerySpec::FromQueryContext(
    const QueryContext& query_context) {
  QuerySpec query_spec;
  for (const EmbeddedFile& query_file : query_context.query_files) {
    DelliciusQuery query;

      if (!google::protobuf::TextFormat::ParseFromString(std::string(query_file.data),
                                               &query)) {
      return absl::InternalError(absl::StrCat(
          "Cannot get RedPath query from embedded file ", query_file.name));
    }
    std::string query_id = query.query_id();
    auto [it, inserted] = query_spec.query_id_to_info.insert(
        {query_id, QuerySpec::QueryInfo{.query = std::move(query)}});
    if (!inserted) {
      return absl::InternalError(
          absl::StrCat("Duplicate query for: ", query_id));
    }
  }
  for (const EmbeddedFile& query_rule : query_context.query_rules) {
    QueryRules rules;
    if (!google::protobuf::TextFormat::ParseFromString(std::string(query_rule.data),
        &rules)) {
      return absl::InternalError(
          absl::StrCat("Cannot get RedPath query rules from embedded file ",
                       query_rule.name));
    }
    for (auto& [query_id, rule] : *rules.mutable_query_id_to_params_rule()) {
      if (auto it = query_spec.query_id_to_info.find(query_id);
          it != query_spec.query_id_to_info.end()) {
        it->second.rule = std::move(rule);
      }
    }
  }
  query_spec.clock = query_context.clock;
  return query_spec;
}

absl::Status QuerySpec::Add(RedpathQuerySpec&& query_spec) {
  if (query_spec.query().query_id().empty()) {
    return absl::InvalidArgumentError("Query id is empty");
  }
  std::string query_id = query_spec.query().query_id();
  if (query_id_to_info.contains(query_id)) {
    return absl::AlreadyExistsError(
        absl::StrCat("Query id ", query_id, " already exists in QuerySpec"));
  }
  std::optional<absl::Duration> timeout = std::nullopt;
  if (query_spec.has_timeout()) {
    ECCLESIA_ASSIGN_OR_RETURN(
        timeout, AbslDurationFromProtoDuration(query_spec.timeout()));
  }
  query_id_to_info[query_id] = {.query = std::move(*query_spec.mutable_query()),
                                .rule = std::move(*query_spec.mutable_rule()),
                                .timeout = std::move(timeout)};
  return absl::OkStatus();
}

}  // namespace ecclesia
