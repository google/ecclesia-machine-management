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

#include "ecclesia/lib/redfish/dellicius/utils/path_util.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "ecclesia/lib/status/macros.h"
#include "single_include/nlohmann/json.hpp"
#include "re2/re2.h"

namespace ecclesia {

namespace {

// Pattern for valid segment within a property path
// Example:
//   <VALID> properties { property: "outer.inner[2].child" type: STRING }
//   <INVALID> properties { property: "outer.inner.2.child" type: STRING }
//   The second example has segments "outer", "inner", "2" and "child" where "2"
//   is an invalid segment.
constexpr LazyRE2 kValidPropertyPathSegment = {
    "^([a-zA-Z#@][\\w#@.]+)(?:\\[([0-9]+)\\]|)$"};

// Splits node expression containing name and index into pair of name and index
// Example: node_name[i] -> [node_name, i]
std::optional<std::pair<std::string, int>> SplitNodeNameIfArrayType(
    absl::string_view node_name) {
  std::string string_index;
  int index;
  std::string node_name_stripped;
  if (!RE2::FullMatch(node_name, *kValidPropertyPathSegment,
                      &node_name_stripped, &string_index)) {
    return std::nullopt;
  }

  if (!absl::SimpleAtoi(string_index, &index)) {
    return std::nullopt;
  }

  return std::pair<std::string, int>(node_name_stripped, index);
}

}  // namespace

std::vector<absl::string_view> SplitExprByDelimiterWithEscape(
    absl::string_view expression, absl::string_view delimiter,
    char escape_character) {
  std::vector<absl::string_view> split_expressions;
  expression = absl::StripAsciiWhitespace(expression);
  if (expression.empty()) return split_expressions;
  if (delimiter.empty() || absl::StrContains(delimiter, escape_character)) {
    split_expressions.push_back(expression);
    return split_expressions;
  }

  // If the expression starts with the delimiter, skip it. Note if delimiter is
  // ' ' and is first character then it would have been stripped already by
  // StripAsciiWhitespace().
  absl::ConsumePrefix(&expression, delimiter);

  size_t start_of_expr = 0;
  size_t next_separator_at = expression.find(delimiter, 0);

  while (next_separator_at != absl::string_view::npos) {
    size_t num_escapes = 0;
    for (size_t pos = next_separator_at;
         pos > start_of_expr && expression[pos - 1] == escape_character;
         --pos) {
      ++num_escapes;
    }
    if (num_escapes % 2 == 0) {
      split_expressions.push_back(
          expression.substr(start_of_expr, next_separator_at - start_of_expr));
      start_of_expr = next_separator_at + delimiter.size();
    }
    next_separator_at =
        expression.find(delimiter, next_separator_at + delimiter.size());
  }
  split_expressions.push_back(expression.substr(start_of_expr));
  return split_expressions;
}

std::vector<std::string> SplitNodeNameForNestedNodes(
    absl::string_view expression) {
  absl::string_view stripped = absl::StripAsciiWhitespace(expression);
  if (stripped.empty()) return {};

  std::vector<std::string> result;
  std::string current_segment;

  for (size_t i = 0; i < stripped.size(); ++i) {
    if (stripped[i] == '\\' && i + 1 < stripped.size() &&
        stripped[i + 1] == '.') {
      current_segment.push_back('.');
      ++i;
    } else if (stripped[i] == '.') {
      result.push_back(std::move(current_segment));
      current_segment.clear();
    } else {
      current_segment.push_back(stripped[i]);
    }
  }
  result.push_back(std::move(current_segment));
  return result;
}

absl::StatusOr<nlohmann::json> ResolveRedPathNodeToJson(
    const nlohmann::json& json_object, absl::string_view node_name) {
  std::vector<std::string> node_names = SplitNodeNameForNestedNodes(node_name);
  if (node_names.empty()) {
    return absl::InternalError("Given NodeName is empty or invalid.");
  }

  nlohmann::json json_object_out;

  auto process_node_name = [&json_object_out](absl::string_view name,
                                              const nlohmann::json& obj) {
    int index = -1;
    std::string node_name = std::string(name);
    if (absl::EndsWith(name, "]")) {
      std::optional<std::pair<std::string, int>> name_and_index =
          SplitNodeNameIfArrayType(name);
      if (name_and_index.has_value()) {
        node_name = name_and_index->first;
        index = name_and_index->second;
      }
    }
    auto it = obj.find(node_name);
    if (it != obj.end()) {
      // Ideally the second call to `process_node_name` can move the *it to
      // `json_object_out`.
      json_object_out = *it;
    } else {
      return absl::InternalError(
          absl::StrCat("Node ", node_name, " not found in json object"));
    }
    if (index >= 0) {
      json_object_out = std::move(json_object_out[index]);
    }
    return absl::OkStatus();
  };

  // Greedy approach to remove unwanted part of the json object. This copies
  // only the node that is required instead of making copies of the entire json
  // object.
  ECCLESIA_RETURN_IF_ERROR(process_node_name(node_names[0], json_object));
  for (int i = 1; i < node_names.size(); ++i) {
    ECCLESIA_RETURN_IF_ERROR(process_node_name(node_names[i], json_object_out));
  }

  return std::move(json_object_out);
}

}  // namespace ecclesia
