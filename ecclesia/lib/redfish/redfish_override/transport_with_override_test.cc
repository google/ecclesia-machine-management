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

#include <memory>
#include <string>
#include <utility>
#include <variant>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "ecclesia/lib/file/test_filesystem.h"
#include "ecclesia/lib/protobuf/parse.h"
#include "ecclesia/lib/redfish/proto/redfish_v1.grpc.pb.h"
#include "ecclesia/lib/redfish/proto/redfish_v1.pb.h"
#include "ecclesia/lib/redfish/proto/redfish_v1_grpc_include.h"
#include "ecclesia/lib/redfish/redfish_override/rf_override.pb.h"
#include "ecclesia/lib/redfish/testing/grpc_dynamic_mockup_server.h"
#include "ecclesia/lib/redfish/transport/grpc_tls_options.h"
#include "ecclesia/lib/redfish/transport/interface.h"
#include "ecclesia/lib/redfish/transport/mocked_interface.h"
#include "ecclesia/lib/testing/proto.h"
#include "ecclesia/lib/testing/status.h"
#include "grpc/grpc_security_constants.h"
#include "grpcpp/security/credentials.h"
#include "grpcpp/security/server_credentials.h"
#include "grpcpp/server.h"
#include "grpcpp/server_builder.h"
#include "grpcpp/server_context.h"
#include "grpcpp/support/status.h"
#include "single_include/nlohmann/json.hpp"

namespace ecclesia {
namespace {

using ::testing::Eq;
using ::testing::Field;
using ::testing::Return;
using ::testing::VariantWith;

class RedfishOverrideTest : public ::testing::Test {
 protected:
  void SetUp() override {
    transport_ = std::make_unique<RedfishTransportMock>();
    transport_mock_ptr_ = transport_.get();
    expected_result1_ = nlohmann::json::parse(R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "test123",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "TestStruct": "tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 1234.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json",
                                              nullptr, false);
    expected_result2_ = nlohmann::json::parse(R"json({
    "@odata.id": "/expected/result/2",
    "TestString": "test456",
    "TestNumber": 456.0,
    "TestBool": false,
    "TestArray":[
      56789.0,
      {
        "TestStruct":"tests0"
      },
      {
        "TestStruct":"tests1"
      },
      {
        "TestStruct":"tests2"
      },
      {
        "TestNumber": 4567.0
      },
      "TestArrayString2",
      [ "TestArrayInArray2" ]
    ]})json",
                                              nullptr, false);
    expected_collection_ = nlohmann::json::parse(R"json({
    "@odata.id": "/expected/result",
    "Members": [
      {
        "@odata.id": "/expected/result/1"
      },
      {
        "@odata.id": "/expected/result/2"
      }
    ]
    })json",
                                                 nullptr, false);
    expected_collection_expand_ = nlohmann::json::parse(R"json(
    {
      "@odata.id": "/expected/result",
      "Members": [
        {
          "@odata.id": "/expected/result/1",
          "TestString": "test123",
          "TestNumber": 123.0,
          "TestBool": true,
          "TestArray":[
            {
              "TestStruct": "tests0"
            },
            {
              "TestStruct": "tests1"
            },
            {
              "TestStruct": "tests2"
            },
            {
              "TestNumber": 1234.0
            },
            "TestArrayString",
            [ "TestArrayInArray1" ]
          ]
        },
        {
          "@odata.id": "/expected/result/2",
          "TestString": "test456",
          "TestNumber": 456.0,
          "TestBool": false,
          "TestArray":[
            56789.0,
            {
              "TestStruct":"tests0"
            },
            {
              "TestStruct":"tests1"
            },
            {
              "TestStruct":"tests2"
            },
            {
              "TestNumber": 4567.0
            },
            "TestArrayString2",
            [ "TestArrayInArray2" ]
          ]
        }
      ]
    })json",
                                                        nullptr, false);

    absl::string_view uri1 = "/expected/result/1";
    absl::string_view uri2 = "/expected/result/2";
    absl::string_view uri1_expand = "/expected/result/1?$expand=.($levels=1)";
    absl::string_view uri_collection = "/expected/result";
    absl::string_view uri_collection_expand =
        "/expected/result?$expand=.($levels=1)";
    EXPECT_CALL(*transport_mock_ptr_, Get(uri1))
        .WillRepeatedly(Return(
            RedfishTransport::Result{.code = 200, .body = expected_result1_}));
    EXPECT_CALL(*transport_mock_ptr_, Get(uri2))
        .WillRepeatedly(Return(
            RedfishTransport::Result{.code = 200, .body = expected_result2_}));
    EXPECT_CALL(*transport_mock_ptr_, Get(uri1_expand))
        .WillRepeatedly(Return(
            RedfishTransport::Result{.code = 200, .body = expected_result1_}));
    EXPECT_CALL(*transport_mock_ptr_, Get(uri_collection))
        .WillRepeatedly(Return(RedfishTransport::Result{
            .code = 200, .body = expected_collection_}));
    EXPECT_CALL(*transport_mock_ptr_, Get(uri_collection_expand))
        .WillRepeatedly(Return(RedfishTransport::Result{
            .code = 200, .body = expected_collection_expand_}));
  }
  std::unique_ptr<RedfishTransportMock> transport_;
  RedfishTransportMock* transport_mock_ptr_;
  nlohmann::json expected_result1_;
  nlohmann::json expected_result2_;
  nlohmann::json expected_collection_;
  nlohmann::json expected_collection_expand_;
};

TEST_F(RedfishOverrideTest, GetOverridePolicyByFileTest) {
  OverridePolicy policy = GetOverridePolicy(GetTestDataDependencyPath(
      "lib/redfish/redfish_override/test_policy.binarypb"));
  OverridePolicy expected_policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestNumber"
                      value: { number_value: 1234 }
                    }
                  }
                  , { field_name: "TestNumber" }]
              }
              override_value: { value: { number_value: 54321 } }
            }
          }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }
                  , { field_name: "TestStruct" }]
              }
              override_value: {
                value: { string_value: "OverrideReplaceByIndex" }
              }
            }
          }]
      }
    }
  )pb");
  EXPECT_THAT(policy, EqualsProto(expected_policy));
}

TEST_F(RedfishOverrideTest, GetOverridePolicyByFileFailedTest) {
  EXPECT_THAT(GetOverridePolicy(GetTestDataDependencyPath(
                  "lib/redfish/redfish_override/do_not_exist.binarypb")),
              EqualsProto(OverridePolicy::default_instance()));
}

TEST_F(RedfishOverrideTest, GetOverridePolicyByServerTest) {
  GrpcDynamicMockupServer mockup_server("barebones_session_auth/mockup.shar",
                                        "localhost", 0);
  auto port = mockup_server.Port();
  ASSERT_THAT(port.has_value(), true);
  std::string policy_str =
      R"pb(override_content_map_uri: {
             key: "/expected/result/1"
             value: {
               override_field:
               [ {
                 action_replace: {
                   object_identifier: {
                     individual_object_identifier:
                     [ { field_name: "TestString" }]
                   }
                   override_value: {
                     value: { string_value: "OverrideReplaceByField" }
                   }
                 }
               }]
             }
           })pb";
  mockup_server.AddOverridePolicy(policy_str);
  StaticBufferBasedTlsOptions options;
  OverridePolicy get_policy =
      GetOverridePolicy("localhost", port, options.GetChannelCredentials());
  OverridePolicy expected_policy = ParseTextProtoOrDie(policy_str);
  EXPECT_THAT(get_policy, EqualsProto(expected_policy));
}

TEST_F(RedfishOverrideTest, GetReplaceValue) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestNumber"
                      value: { number_value: 1234 }
                    }
                  }
                  , { field_name: "TestNumber" }]
              }
              override_value: { value: { number_value: 54321 } }
            }
          }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }
                  , { field_name: "TestStruct" }]
              }
              override_value: {
                value: { string_value: "OverrideReplaceByIndex" }
              }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "OverrideReplaceByField",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {"TestStruct":"OverrideReplaceByIndex"},
      {
        "TestStruct":"tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 54321.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetExpandReplaceValue) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestNumber"
                      value: { number_value: 1234 }
                    }
                  }
                  , { field_name: "TestNumber" }]
              }
              override_value: { value: { number_value: 54321 } }
            }
          }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }
                  , { field_name: "TestStruct" }]
              }
              override_value: {
                value: { string_value: "OverrideReplaceByIndex" }
              }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "OverrideReplaceByField",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {"TestStruct":"OverrideReplaceByIndex"},
      {
        "TestStruct":"tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 54321.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1?$expand=.($levels=1)");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetReplaceValueRegex) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_regex: {
      key: "/expected/(.*)/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "OverrideReplaceByField",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "TestStruct":"tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 1234.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]

    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetAddValue) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_add: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "AddField" }]
            }
            override_value: { value: { string_value: "OverrideAdd" } }
          }
        }
          , {
            action_add: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }]
              }
              override_value: {
                value: {
                  struct_value: {
                    fields {
                      key: "TestAddArrayString"
                      value: { string_value: "tests1" }
                    }
                    fields {
                      key: "TestAddArrayNumber"
                      value: { number_value: 98765.0 }
                    }
                  }
                }
              }
            }
          }
          , {
            action_add: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 1 }
                  , { field_name: "AddField" }]
              }
              override_value: { value: { string_value: "AddValue" } }
            }
          }
          , {
            action_add: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestStruct"
                      value: { string_value: "tests2" }
                    }
                  }
                  , { field_name: "AddField" }]
              }
              override_value: { value: { string_value: "AddValue" } }
            }
          }
          , {
            action_add: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 5 }]
              }
              override_value: { value: { string_value: "AddValue" } }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });
  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "AddField":"AddValue",
        "TestStruct":"tests1"
      },
      {
        "TestStruct": "tests2",
        "AddField":"AddValue"
      },
      {

        "TestNumber":1234.0
      },
      "TestArrayString",
      ["TestArrayInArray1", "AddValue"],
      {
        "TestAddArrayNumber":98765.0,
        "TestAddArrayString":"tests1"
      }
    ],
    "TestBool":true,
    "TestNumber":123.0,
    "TestString":"test123",
    "AddField":"OverrideAdd"
  })json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetClear) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/2"
      value: {
        override_field:
        [ {
          action_clear: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
          }
        }
          , {
            action_clear: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestStruct"
                      value: { string_value: "tests2" }
                    }
                  }]
              }
            }
          }
          , {
            action_clear: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }]
              }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });
  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/2",
    "TestArray":[
      {"TestStruct":"tests0"},
      {"TestStruct":"tests1"},
      {"TestNumber":4567.0},
      "TestArrayString2",
      ["TestArrayInArray2"]
    ],
    "TestBool":false,
    "TestNumber":456.0
  })json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/2");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetClearFieldMissingLeavesPayloadIntact) {
  // Clearing a field that the payload does not contain used to hand an end()
  // iterator to nlohmann::basic_json::erase, which forwarded it to
  // std::map::erase and corrupted the heap. The override must be rejected and
  // the payload returned untouched.
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_clear: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "NoSuchField" }]
            }
          }
        }
          , {
            action_clear: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }
                  , { field_name: "NoSuchNestedField" }]
              }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_result1_));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetClearFieldOfNonObjectLeavesPayloadIntact) {
  // "TestString" resolves to a JSON string, so clearing a field underneath it
  // reaches nlohmann::basic_json::erase with a primitive value. nlohmann
  // handles that by throwing.
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_clear: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }, { field_name: "NoSuchField" }]
            }
          }
        }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_result1_));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, ReplaceTypeFail) {
  OverridePolicy replace_policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: { value: { number_value: 1.0 } }
          }
        }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&replace_policy]() -> absl::StatusOr<OverridePolicy> {
        return replace_policy;
      });

  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
}

TEST_F(RedfishOverrideTest, AddArrayFail) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_add: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestArray" }
                , { array_idx: 0 }]
            }
            override_value: { value: { string_value: "test" } }
          }
        }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  EXPECT_THAT(res_get, IsOk());
}

TEST_F(RedfishOverrideTest, EmptyIdentifierFail) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_add: {
            object_identifier: {
              individual_object_identifier:
              [ {}]
            }
            override_value: { value: { string_value: "test" } }
          }
        }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  EXPECT_THAT(res_get, IsOk());
}

TEST_F(RedfishOverrideTest, OverridePolicyFetchedOnce) {
  int count = 0;
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_), [&count]() -> absl::StatusOr<OverridePolicy> {
        ++count;
        return OverridePolicy::default_instance();
      });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "test123",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "TestStruct": "tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 1234.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  auto res_get1 = rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get1, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get1->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get1->body), Eq(expected_get));
  EXPECT_THAT(res_get1->code, Eq(200));
  auto res_get2 = rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get2, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get2->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get2->body), Eq(expected_get));
  EXPECT_THAT(res_get2->code, Eq(200));
  EXPECT_THAT(count, Eq(1));
}

TEST_F(RedfishOverrideTest, FailedGetNoOverride) {
  int count = 0;
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_), [&count]() -> absl::StatusOr<OverridePolicy> {
        count++;
        return absl::InternalError("test fail");
      });
  EXPECT_CALL(*transport_mock_ptr_, Get(absl::string_view("/my/test/uri")))
      .WillRepeatedly(Return(absl::InternalError("test fail")));
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/my/test/uri");
  ASSERT_THAT(res_get, IsStatusInternal());
  // We expect the count to be 1 since it should be gotten once in ctor and
  // not in Get() because the underlying transport Get fails.
  EXPECT_THAT(count, Eq(1));
}

TEST_F(RedfishOverrideTest, GetReplaceValueFailedOverride) {
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_), []() -> absl::StatusOr<OverridePolicy> {
        return absl::InternalError("test fail");
      });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "test123",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "TestStruct": "tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 1234.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, GetSucceedsWithOverrideAfterInitialFetchFails) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }]
      }
    }
  )pb");
  int count = 0;
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy, &count]() -> absl::StatusOr<OverridePolicy> {
        if (count++ == 0) {
          return absl::InternalError("test fail");
        }
        return policy;
      });

  absl::string_view expected_get_str = R"json({
    "@odata.id": "/expected/result/1",
    "TestString": "OverrideReplaceByField",
    "TestNumber": 123.0,
    "TestBool": true,
    "TestArray":[
      {
        "TestStruct": "tests0"
      },
      {
        "TestStruct": "tests1"
      },
      {
        "TestStruct": "tests2"
      },
      {
        "TestNumber": 1234.0
      },
      "TestArrayString",
      [ "TestArrayInArray1" ]
    ]})json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get1 =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get1, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get1->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get1->body), Eq(expected_get));
  EXPECT_THAT(res_get1->code, Eq(200));

  absl::StatusOr<RedfishTransport::Result> res_get2 =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get2, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get2->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get2->body), Eq(expected_get));
  EXPECT_THAT(res_get2->code, Eq(200));
}

TEST_F(RedfishOverrideTest, NotFoundCachesEmptyPolicy) {
  int count = 0;
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_), [&count]() -> absl::StatusOr<OverridePolicy> {
        ++count;
        return absl::NotFoundError("no policy");
      });
  EXPECT_THAT(count, Eq(1));

  for (int i = 0; i < 3; ++i) {
    EXPECT_THAT(rf_override->Get("/expected/result/1"),
                IsOkAndHolds(
                    Field(&RedfishTransport::Result::body,
                          VariantWith<nlohmann::json>(Eq(expected_result1_)))));
  }
  EXPECT_THAT(count, Eq(1));
}

TEST_F(RedfishOverrideTest,
       UnimplementedAfterTransientFailureCachesEmptyPolicy) {
  int count = 0;
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_), [&count]() -> absl::StatusOr<OverridePolicy> {
        if (++count == 1) return absl::UnavailableError("BMC starting");
        return absl::UnimplementedError("no override service");
      });
  EXPECT_THAT(count, Eq(1));

  // First GET retries after the transient constructor failure and caches an
  // empty policy upon receiving UNIMPLEMENTED.
  EXPECT_THAT(rf_override->Get("/expected/result/1"), IsOk());
  EXPECT_THAT(count, Eq(2));

  // Subsequent GETs do not invoke the callback again.
  EXPECT_THAT(rf_override->Get("/expected/result/1"), IsOk());
  EXPECT_THAT(rf_override->Get("/expected/result/1"), IsOk());
  EXPECT_THAT(count, Eq(2));
}

TEST(TryGetOverridePolicyTest, PreservesGrpcErrorCode) {
  class ErrorOverrideService final : public GrpcRedfishV1::Service {
   public:
    void set_status(grpc::Status status) {
      absl::MutexLock lock(mu_);
      status_ = std::move(status);
    }

    grpc::Status GetOverridePolicy(
        grpc::ServerContext* /*context*/,
        const redfish::v1::GetOverridePolicyRequest* /*request*/,
        redfish::v1::GetOverridePolicyResponse* /*response*/) override {
      absl::MutexLock lock(mu_);
      return status_;
    }

   private:
    absl::Mutex mu_;
    grpc::Status status_ ABSL_GUARDED_BY(mu_){grpc::StatusCode::NOT_FOUND,
                                              "policy not found"};
  };

  ErrorOverrideService service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort(
      "localhost:0", grpc::experimental::LocalServerCredentials(LOCAL_TCP),
      &port);
  builder.RegisterService(&service);
  std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(port, 0);

  std::shared_ptr<grpc::ChannelCredentials> creds =
      grpc::experimental::LocalCredentials(LOCAL_TCP);
  EXPECT_THAT(TryGetOverridePolicy("localhost", port, creds),
              IsStatusNotFound());

  service.set_status(
      grpc::Status(grpc::StatusCode::UNIMPLEMENTED, "not implemented"));
  EXPECT_THAT(TryGetOverridePolicy("localhost", port, creds),
              IsStatusUnimplemented());

  service.set_status(
      grpc::Status(grpc::StatusCode::UNAVAILABLE, "temporarily unavailable"));
  EXPECT_THAT(TryGetOverridePolicy("localhost", port, creds),
              IsStatusUnavailable());

  server->Shutdown();
}

TEST_F(RedfishOverrideTest, GetReplaceValueUsingExpand) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_uri: {
      key: "/expected/result/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: {
              value: { string_value: "OverrideReplaceByField" }
            }
          }
        }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , {
                    array_field: {
                      field_name: "TestNumber"
                      value: { number_value: 1234 }
                    }
                  }
                  , { field_name: "TestNumber" }]
              }
              override_value: { value: { number_value: 54321 } }
            }
          }
          , {
            action_replace: {
              object_identifier: {
                individual_object_identifier:
                [ { field_name: "TestArray" }
                  , { array_idx: 0 }
                  , { field_name: "TestStruct" }]
              }
              override_value: {
                value: { string_value: "OverrideReplaceByIndex" }
              }
            }
          }]
      }
    }
  )pb");
  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  absl::string_view expected_get_str = R"json({
      "@odata.id": "/expected/result",
      "Members": [
        {
          "@odata.id": "/expected/result/1",
          "TestString": "OverrideReplaceByField",
          "TestNumber": 123.0,
          "TestBool": true,
          "TestArray":[
            {
              "TestStruct": "OverrideReplaceByIndex"
            },
            {
              "TestStruct": "tests1"
            },
            {
              "TestStruct": "tests2"
            },
            {
              "TestNumber": 54321.0
            },
            "TestArrayString",
            [ "TestArrayInArray1" ]
          ]
        },
        {
          "@odata.id": "/expected/result/2",
          "TestString": "test456",
          "TestNumber": 456.0,
          "TestBool": false,
          "TestArray":[
            56789.0,
            {
              "TestStruct":"tests0"
            },
            {
              "TestStruct":"tests1"
            },
            {
              "TestStruct":"tests2"
            },
            {
              "TestNumber": 4567.0
            },
            "TestArrayString2",
            [ "TestArrayInArray2" ]
          ]
        }
      ]
    })json";
  nlohmann::json expected_get =
      nlohmann::json::parse(expected_get_str, nullptr, false);
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result?$expand=.($levels=1)");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  EXPECT_THAT(std::get<nlohmann::json>(res_get->body), Eq(expected_get));
  EXPECT_THAT(res_get->code, Eq(200));
}

TEST_F(RedfishOverrideTest, InvalidRegexInPolicy) {
  OverridePolicy policy = ParseTextProtoOrDie(R"pb(
    override_content_map_regex: {
      key: "/expected/(.*)/1"
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: { value: { string_value: "ValidOverride" } }
          }
        }]
      }
    }
    override_content_map_regex: {
      key: "["  # Invalid regex: unbalanced bracket
      value: {
        override_field:
        [ {
          action_replace: {
            object_identifier: {
              individual_object_identifier:
              [ { field_name: "TestString" }]
            }
            override_value: { value: { string_value: "InvalidOverride" } }
          }
        }]
      }
    }
  )pb");

  auto rf_override = std::make_unique<RedfishTransportWithOverride>(
      std::move(transport_),
      [&policy]() -> absl::StatusOr<OverridePolicy> { return policy; });

  // Verify valid regex still works.
  absl::StatusOr<RedfishTransport::Result> res_get =
      rf_override->Get("/expected/result/1");
  ASSERT_THAT(res_get, IsOk());
  ASSERT_TRUE(std::holds_alternative<nlohmann::json>(res_get->body));
  nlohmann::json json = std::get<nlohmann::json>(res_get->body);
  EXPECT_THAT(json["TestString"], Eq("ValidOverride"));
}

}  // namespace
}  // namespace ecclesia
