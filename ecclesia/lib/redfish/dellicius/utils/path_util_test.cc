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

#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "single_include/nlohmann/json.hpp"

namespace ecclesia {

namespace {

using ::testing::ElementsAre;

TEST(PathUtilTest, CheckNodeNameSplitsAsExpected) {
  // Nested nodes
  {
    std::vector<std::string> result =
        SplitNodeNameForNestedNodes(" Thresholds.UpperCritical.@odata\\.id ");
    std::vector<std::string> expected_nodes = {"Thresholds", "UpperCritical",
                                               "@odata.id"};
    EXPECT_EQ(result, expected_nodes);
  }
  // No nesting
  {
    std::vector<std::string> result = SplitNodeNameForNestedNodes("Thresholds");
    std::vector<std::string> expected_nodes = {"Thresholds"};
    EXPECT_EQ(result, expected_nodes);
  }
  // Empty
  {
    std::vector<std::string> result = SplitNodeNameForNestedNodes(" ");
    EXPECT_TRUE(result.empty());
  }
}

std::vector<std::string> LegacySplitNodeNameForNestedNodes(
    absl::string_view expression) {
  absl::string_view stripped = absl::StripAsciiWhitespace(expression);
  if (stripped.empty()) return {};
  return absl::StrSplit(
      absl::StrReplaceAll(absl::StrReplaceAll(stripped, {{".", " "}}),
                          {{"\\ ", "."}}),
      ' ');
}

TEST(PathUtilTest, CompareOptimizedAgainstLegacySplitNodeName) {
  std::vector<absl::string_view> test_cases = {
      " Thresholds.UpperCritical.@odata\\.id ",
      "Thresholds",
      " ",
      "",
      "#LogService\\.ClearLog",
      "Actions.#Chassis\\.Reset",
      "Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo",
      "Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo.@odata\\.id",
      "$Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo.@odata\\.id",
      "Storage@odata\\.count",
      "a.b.c",
      "a\\.b.c\\.d",
      "a\\\\.b",
      "multiple..dots",
      ".leading.dot",
      "trailing.dot.",
      "\\..escaped.leading",
  };

  for (absl::string_view expr : test_cases) {
    EXPECT_EQ(SplitNodeNameForNestedNodes(expr),
              LegacySplitNodeNameForNestedNodes(expr))
        << "Mismatch for expression: '" << expr << "'";
  }
}

TEST(PathUtilTest, CheckNodeNameCorrectlyResolvesToJsonObj) {
  // No Nesting
  {
    nlohmann::json redfish_object = nlohmann::json::parse(R"json(
      {
        "Reading": 90
      }
    )json");

    absl::StatusOr<nlohmann::json> json_out =
        ResolveRedPathNodeToJson(redfish_object, "Reading");
    EXPECT_TRUE(json_out.ok());
    EXPECT_EQ(json_out->get<double>(), 90);
  }

  // Multiple nested objects
  {
    nlohmann::json redfish_object = nlohmann::json::parse(R"json(
      {
        "Thresholds": {
          "UpperCritical": {
              "Reading": 90
          }
        }
      }
    )json");
    absl::StatusOr<nlohmann::json> json_out = ResolveRedPathNodeToJson(
        redfish_object, "Thresholds.UpperCritical.Reading");
    EXPECT_TRUE(json_out.ok());
    EXPECT_EQ(json_out->get<double>(), 90);
  }

  // Multiple nested objects
  {
    nlohmann::json redfish_object = nlohmann::json::parse(R"json(
      {
        "Ethernet": {
          "AssociatedMACAddresses": [
              "e4:5e:1b:68:f0:67"
          ]
        }
      }
    )json");
    ASSERT_TRUE(redfish_object != nullptr);
    absl::StatusOr<nlohmann::json> json_out = ResolveRedPathNodeToJson(
        redfish_object, "Ethernet.AssociatedMACAddresses[0]");
    EXPECT_TRUE(json_out.ok());
    EXPECT_EQ(json_out->get<std::string>(), "e4:5e:1b:68:f0:67");
  }

  // Null Redfish Object
  {
    auto redfish_object = nlohmann::json::parse(R"json({})json");
    absl::StatusOr<nlohmann::json> json_out = ResolveRedPathNodeToJson(
        redfish_object, "Thresholds.UpperCritical.Reading");
    EXPECT_TRUE(!json_out.ok());
  }

  // Partial resolution also gives null object.
  {
    nlohmann::json redfish_object = nlohmann::json::parse(R"json(
      {
        "Thresholds": {
          "UpperCritical": {
          }
        }
      }
    )json");
    absl::StatusOr<nlohmann::json> json_out = ResolveRedPathNodeToJson(
        redfish_object, "Thresholds.UpperCritical.Reading");
    EXPECT_TRUE(!json_out.ok());
  }
}

TEST(PathUtilTest, CheckNodeNameWithDot) {
  // No nesting
  {
    std::vector<std::string> result =
        SplitNodeNameForNestedNodes("#LogService\\.ClearLog");
    std::vector<std::string> expected_nodes = {"#LogService.ClearLog"};
    EXPECT_EQ(result, expected_nodes);
  }
  // Nested nodes
  {
    std::vector<std::string> result =
        SplitNodeNameForNestedNodes("Actions.#Chassis\\.Reset");
    std::vector<std::string> expected_nodes = {"Actions", "#Chassis.Reset"};
    EXPECT_EQ(result, expected_nodes);
  }
  {
    std::vector<std::string> result = SplitNodeNameForNestedNodes(
        "Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo");
    std::vector<std::string> expected_nodes = {"Actions", "#Chassis.Reset",
                                               "@Redfish.ActionInfo"};
    EXPECT_EQ(result, expected_nodes);
  }
  {
    std::vector<std::string> result = SplitNodeNameForNestedNodes(
        "Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo.@odata\\.id");
    std::vector<std::string> expected_nodes = {
        "Actions", "#Chassis.Reset", "@Redfish.ActionInfo", "@odata.id"};
    EXPECT_EQ(result, expected_nodes);
  }
  {
    std::vector<std::string> result = SplitNodeNameForNestedNodes(
        "$Actions.#Chassis\\.Reset.@Redfish\\.ActionInfo.@odata\\.id");
    std::vector<std::string> expected_nodes = {
        "$Actions", "#Chassis.Reset", "@Redfish.ActionInfo", "@odata.id"};
    EXPECT_EQ(result, expected_nodes);
  }
  {
    std::vector<std::string> result =
        SplitNodeNameForNestedNodes("Storage@odata\\.count");
    std::vector<std::string> expected_nodes = {"Storage@odata.count"};
    EXPECT_EQ(result, expected_nodes);
  }
}

TEST(PathUtilTest, CheckEscapeCharacterParsedAsExpected) {
  // Escape whitespace characters when using whitespace as delimiter.
  std::vector<absl::string_view> result = SplitExprByDelimiterWithEscape(
      "PCI\\ Error\\ and\\ dump and test", " ", '\\');
  std::vector<absl::string_view> expected_nodes = {"PCI\\ Error\\ and\\ dump",
                                                   "and", "test"};
  EXPECT_EQ(result, expected_nodes);
}

TEST(PathUtilTest, SplitExprWithDelimiterAsFirstCharacter) {
  // Delimiter as first character.
  std::vector<absl::string_view> result =
      SplitExprByDelimiterWithEscape(".PCI\\.Error", ".", '\\');
  std::vector<absl::string_view> expected_nodes = {"PCI\\.Error"};
  EXPECT_EQ(result, expected_nodes);
}

TEST(PathUtilTest, SplitExprWithAllWhitespacesEscaped) {
  // Nothing to split, all white spaces escaped.
  std::vector<absl::string_view> result =
      SplitExprByDelimiterWithEscape("PCI\\ Error\\", " ", '\\');
  std::vector<absl::string_view> expected_nodes = {"PCI\\ Error\\"};
  EXPECT_EQ(result, expected_nodes);
}

TEST(PathUtilTest, SplitExprWithEmptyDelimiter) {
  EXPECT_THAT(SplitExprByDelimiterWithEscape("abc", "", '\\'),
              ElementsAre("abc"));
}

TEST(PathUtilTest, SplitExprWithMultiCharDelimiter) {
  EXPECT_THAT(SplitExprByDelimiterWithEscape("foo::bar::baz", "::", '\\'),
              ElementsAre("foo", "bar", "baz"));
  // Leading multi-character delimiter and escaped multi-character delimiter.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("::foo\\::bar::baz", "::", '\\'),
              ElementsAre("foo\\::bar", "baz"));
  // Consecutive multi-character delimiters.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("foo::::bar", "::", '\\'),
              ElementsAre("foo", "", "bar"));
  EXPECT_THAT(SplitExprByDelimiterWithEscape("::::foo", "::", '\\'),
              ElementsAre("", "foo"));
}

TEST(PathUtilTest, SplitExprWithEscapedEscapeCharacter) {
  // Even number of escape characters before delimiter: delimiter is unescaped.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("foo\\\\ bar", " ", '\\'),
              ElementsAre("foo\\\\", "bar"));
  // Odd number of escape characters before delimiter: delimiter is escaped.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("foo\\\\\\ bar", " ", '\\'),
              ElementsAre("foo\\\\\\ bar"));
  // Escaped escape character before multi-character delimiter.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("foo\\\\::bar", "::", '\\'),
              ElementsAre("foo\\\\", "bar"));
}

TEST(PathUtilTest, SplitExprWithLeadingEscapeCharacters) {
  // Even number of leading escape characters at index 0: delimiter is
  // unescaped.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("\\\\ bar", " ", '\\'),
              ElementsAre("\\\\", "bar"));
  // Odd number of leading escape characters at index 0: delimiter is escaped.
  EXPECT_THAT(SplitExprByDelimiterWithEscape("\\ bar", " ", '\\'),
              ElementsAre("\\ bar"));
}

TEST(PathUtilTest, SplitExprWithDelimiterContainingEscapeCharacter) {
  EXPECT_THAT(SplitExprByDelimiterWithEscape("x\\a\\a\\y", "a\\", '\\'),
              ElementsAre("x\\a\\a\\y"));
  EXPECT_THAT(SplitExprByDelimiterWithEscape("  foo\\bar  ", "\\", '\\'),
              ElementsAre("foo\\bar"));
  EXPECT_TRUE(SplitExprByDelimiterWithEscape("   ", "a\\", '\\').empty());
}

}  // namespace

}  // namespace ecclesia
