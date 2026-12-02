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

#include "ecclesia/lib/redfish/transport/http_redfish_intf.h"

#include <stdint.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "ecclesia/lib/http/cred.pb.h"
#include "ecclesia/lib/http/curl_client.h"
#include "ecclesia/lib/network/testing.h"
#include "ecclesia/lib/redfish/interface.h"
#include "ecclesia/lib/redfish/property_definitions.h"
#include "ecclesia/lib/redfish/testing/fake_redfish_server.h"
#include "ecclesia/lib/redfish/testing/grpc_dynamic_mockup_server.h"
#include "ecclesia/lib/redfish/timing/query_timeout_manager.h"
#include "ecclesia/lib/redfish/transport/cache.h"
#include "ecclesia/lib/redfish/transport/grpc.h"
#include "ecclesia/lib/redfish/transport/grpc_tls_options.h"
#include "ecclesia/lib/redfish/transport/http.h"
#include "ecclesia/lib/redfish/transport/interface.h"
#include "ecclesia/lib/testing/status.h"
#include "ecclesia/lib/thread/thread.h"
#include "ecclesia/lib/time/clock_fake.h"
#include "grpcpp/server_context.h"
#include "grpcpp/support/status.h"
#include "single_include/nlohmann/json.hpp"
#include "tensorflow_serving/util/net_http/public/response_code_enum.h"
#include "tensorflow_serving/util/net_http/server/public/server_request_interface.h"

namespace ecclesia {
namespace {

using ::testing::ElementsAre;
using ::testing::Eq;
using ::testing::Gt;
using ::testing::UnorderedElementsAre;

using ::tensorflow::serving::net_http::HTTPStatusCode;
using ::tensorflow::serving::net_http::ServerRequestInterface;
using ::tensorflow::serving::net_http::SetContentType;

constexpr absl::string_view kSystemUri = "/redfish/v1/Systems/system";
constexpr char kChassisUri[] = "/redfish/v1/Chassis/chassis";
constexpr absl::string_view kRedfishErrorBody =
    R"json({"error": {"code": "Base.1.8.GeneralError"}})json";

TEST(HttpRedfishInterfaceMultithreadedTest, NoMultithreadedIssuesOnGet) {
  // Number of threads to test with.
  static constexpr int kThreads = 5;
  // Number of requests made by each thread.
  static constexpr int kRequestsPerThread = 20;

  // Create the RedfishInterface. Do not use caching in order to exercise the
  // full HTTP stack.
  CurlHttpClient client(LibCurlProxy::CreateInstance(), HttpCredential());
  auto server =
      std::make_unique<FakeRedfishServer>("barebones_session_auth/mockup.shar");
  std::vector<std::unique_ptr<ThreadInterface>> threads;
  auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
      ecclesia::LibCurlProxy::CreateInstance(), ecclesia::HttpCredential());
  auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
      std::move(curl_http_client),
      absl::StrFormat("%s:%d", server->GetConfig().hostname,
                      server->GetConfig().port));
  auto cache = std::make_unique<ecclesia::NullCache>(transport.get());
  auto intf = NewHttpInterface(std::move(transport), std::move(cache),
                               RedfishInterface::kTrusted);

  // Create the work for each thread.
  auto my_getter_func = [&intf]() {
    for (int req = 0; req < kRequestsPerThread; ++req) {
      auto result = intf->GetRoot();
      ASSERT_TRUE(result.status().ok()) << result.status().message();
      EXPECT_THAT(result.httpcode(), Eq(200));
      nlohmann::json expected =
          nlohmann::json::parse(R"json({
  "@odata.context": "/redfish/v1/$metadata#ServiceRoot.ServiceRoot",
  "@odata.id": "/redfish/v1",
  "@odata.type": "#ServiceRoot.v1_5_0.ServiceRoot",
  "Chassis": {
  "@odata.id": "/redfish/v1/Chassis"
  },
  "EventService": {
      "@odata.id": "/redfish/v1/EventService"
  },
  "Id": "RootService",
  "Links": {
  "Sessions": {
    "@odata.id": "/redfish/v1/SessionService/Sessions"
  }
  },
  "Name": "Root Service",
  "RedfishVersion": "1.6.1"
})json",
                                nullptr, /*allow_exceptions=*/false);
      EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr,
                                        /*allow_exceptions=*/false),
                  Eq(expected));
    }
  };

  // Create a bunch of threads and make them do the same work.
  auto* thread_factory = GetDefaultThreadFactory();
  threads.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    threads.push_back(thread_factory->New(my_getter_func));
  }
  for (auto& t : threads) {
    t->Join();
  }
}

// Test harness to start a FakeRedfishServer and create a RedfishInterface
// for testing.
class HttpRedfishInterfaceTest : public ::testing::Test {
 protected:
  HttpRedfishInterfaceTest() {
    server_ = std::make_unique<ecclesia::FakeRedfishServer>(
        "barebones_session_auth/mockup.shar");
    auto config = server_->GetConfig();
    ecclesia::HttpCredential creds;
    auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
        ecclesia::LibCurlProxy::CreateInstance(), creds);
    auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
        std::move(curl_http_client),
        absl::StrFormat("%s:%d", config.hostname, config.port));
    auto cache_factory = [this](RedfishTransport* transport) {
      return std::make_unique<ecclesia::TimeBasedCache>(transport, &clock_,
                                                        absl::Minutes(1));
    };
    auto cache = std::make_unique<ecclesia::TimeBasedCache>(
        transport.get(), &clock_, absl::Minutes(1));
    intf_ = NewHttpInterface(std::move(transport), cache_factory,
                             RedfishInterface::kTrusted);
  }

  // Creates a RedfishInterface to `server_` whose TimeBasedCache stores
  // responses according to `code_policy`.
  std::unique_ptr<RedfishInterface> CreateInterfaceWithCodePolicy(
      HttpCodeCachePolicy code_policy) {
    auto config = server_->GetConfig();
    auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
        ecclesia::LibCurlProxy::CreateInstance(), ecclesia::HttpCredential());
    auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
        std::move(curl_http_client),
        absl::StrFormat("%s:%d", config.hostname, config.port));
    auto cache_factory = [this, code_policy](RedfishTransport* transport) {
      return std::make_unique<ecclesia::TimeBasedCache>(
          transport, &clock_, absl::Minutes(1), std::nullopt,
          /*deep_cache=*/false, /*enable_blocklist=*/true, code_policy);
    };
    return NewHttpInterface(std::move(transport), cache_factory,
                            RedfishInterface::kTrusted);
  }

  ecclesia::FakeClock clock_;
  std::unique_ptr<ecclesia::FakeRedfishServer> server_;
  std::unique_ptr<RedfishInterface> intf_;
};

// Test harness to start a GrpcDynamicMockupServer and create a RedfishInterface
// for testing.
class HttpRedfishInterfaceWithGrpcTest : public ::testing::Test {
 protected:
  HttpRedfishInterfaceWithGrpcTest() {
    int port = ecclesia::FindUnusedPortOrDie();
    server_ = std::make_unique<ecclesia::GrpcDynamicMockupServer>(
        "barebones_session_auth/mockup.shar", "localhost", port);
    StaticBufferBasedTlsOptions options;
    options.SetToInsecure();
    absl::StatusOr<std::unique_ptr<RedfishTransport>> transport =
        CreateGrpcRedfishTransport(absl::StrCat("localhost:", port), {},
                                   options.GetChannelCredentials());
    CHECK_OK(transport.status());
    auto cache_factory = [this](RedfishTransport* transport) {
      return std::make_unique<ecclesia::TimeBasedCache>(transport, &clock_,
                                                        cache_duration_);
    };
    intf_ = NewHttpInterface(std::move(*transport), cache_factory,
                             RedfishInterface::kTrusted);
  }

  ecclesia::FakeClock clock_;
  // `notification_` must be declared before `server_` and `intf_` to ensure it
  // is destroyed after them. The server uses `notification_` in its handlers,
  // so the notification must outlive the server.
  absl::Notification notification_;
  std::unique_ptr<ecclesia::GrpcDynamicMockupServer> server_;
  std::unique_ptr<RedfishInterface> intf_;
  absl::Duration cache_duration_ = absl::Seconds(1);
};

TEST_F(HttpRedfishInterfaceTest, UpdateTransport) {
  // Spin up a second server as a second endpoint to connect to.
  auto server2 = std::make_unique<ecclesia::FakeRedfishServer>(
      "barebones_session_auth/mockup.shar");
  auto config = server2->GetConfig();

  // Set up handlers on the second server to return a different payload.
  constexpr absl::string_view kSecondServerResponse = R"json({
  "@odata.id": "/redfish/v1/Chassis/chassis",
  "Id": "1",
  "Name": "MyTestResource",
  "Description": "My Test Resource"
})json";
  int called_count = 0;
  server2->AddHttpGetHandler(kChassisUri, [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(kSecondServerResponse);
    req->Reply();
  });

  // First GET should fetch from the original server.
  EXPECT_TRUE(intf_->IsTrusted());
  EXPECT_THAT(nlohmann::json::parse(
                  intf_->CachedGetUri(kChassisUri).DebugString(), nullptr,
                  /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/chassis",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "chassis",
    "Status": {
        "State": "StandbyOffline"
    }
})json")));

  // Update the endpoint.
  {
    ecclesia::HttpCredential creds;
    auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
        ecclesia::LibCurlProxy::CreateInstance(), creds);
    auto new_transport = ecclesia::HttpRedfishTransport::MakeNetwork(
        std::move(curl_http_client),
        absl::StrFormat("%s:%d", config.hostname, config.port));
    intf_->UpdateTransport(std::move(new_transport),
                           RedfishInterface::kUntrusted);
  }
  // Subsequent GET should fetch from the new server. The cache should be wiped.
  EXPECT_FALSE(intf_->IsTrusted());
  EXPECT_THAT(nlohmann::json::parse(
                  intf_->CachedGetUri(kChassisUri).DebugString(), nullptr,
                  /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(kSecondServerResponse)));
  EXPECT_THAT(called_count, Eq(1));

  // Cache policy should be followed. Verify the cached copy is returned.
  EXPECT_THAT(nlohmann::json::parse(
                  intf_->CachedGetUri(kChassisUri).DebugString(), nullptr,
                  /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(kSecondServerResponse)));
  EXPECT_THAT(called_count, Eq(1));

  // Verify after advancing time, a fresh copy is returned.
  clock_.AdvanceTime(absl::Minutes(2));
  EXPECT_THAT(nlohmann::json::parse(
                  intf_->CachedGetUri(kChassisUri).DebugString(), nullptr,
                  /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(kSecondServerResponse)));
  EXPECT_THAT(called_count, Eq(2));
}

TEST_F(HttpRedfishInterfaceTest, GetRoot) {
  RedfishVariant root = intf_->GetRoot();
  EXPECT_THAT(nlohmann::json::parse(root.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
  "@odata.context": "/redfish/v1/$metadata#ServiceRoot.ServiceRoot",
  "@odata.id": "/redfish/v1",
  "@odata.type": "#ServiceRoot.v1_5_0.ServiceRoot",
  "Chassis": {
      "@odata.id": "/redfish/v1/Chassis"
  },
  "EventService": {
      "@odata.id": "/redfish/v1/EventService"
  },
  "Id": "RootService",
  "Links": {
      "Sessions": {
          "@odata.id": "/redfish/v1/SessionService/Sessions"
      }
  },
  "Name": "Root Service",
  "RedfishVersion": "1.6.1"
})json")));
}

TEST_F(HttpRedfishInterfaceWithGrpcTest, GetRootWithTimeout) {
  std::string expected_str = R"json({
    "@odata.context": "/redfish/v1/$metadata#ServiceRoot.ServiceRoot",
    "@odata.id": "/redfish/v1",
    "@odata.type": "#ServiceRoot.v1_5_0.ServiceRoot",
    "Chassis": {
        "@odata.id": "/redfish/v1/Chassis"
    },
    "EventService": {
        "@odata.id": "/redfish/v1/EventService"
    },
    "Id": "RootService",
    "Links": {
        "Sessions": {
            "@odata.id": "/redfish/v1/SessionService/Sessions"
        }
    },
    "Name": "Root Service",
    "RedfishVersion": "1.6.1"
   })json";
  // Test that request is successful when a timeout is set.
  // copy the string here since json::parse does a std::forward.
  ecclesia::QueryTimeoutManager timeout_mgr(clock_, absl::Seconds(100));
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());
  RedfishVariant root = intf_->GetRoot({.timeout_manager = &timeout_mgr});
  EXPECT_THAT(nlohmann::json::parse(root.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(std::string(expected_str))));
  ASSERT_THAT(timeout_mgr.EndTiming(), ecclesia::IsOk());
  // Make the server wait till after the timeout to return the response.
  clock_.Sleep(cache_duration_);
  server_->AddHttpGetHandler(
      "/redfish/v1",
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        response->set_json_str(expected_str);
        response->set_code(200);
        // Wait to purposefully exceed the timeout.
        notification_.WaitForNotification();
        return grpc::Status::OK;
      });
  ecclesia::QueryTimeoutManager timeout_mgr2(clock_, absl::Milliseconds(100));
  ASSERT_THAT(timeout_mgr2.StartTiming(), IsOk());
  RedfishVariant second_root_request =
      intf_->GetRoot({.timeout_manager = &timeout_mgr2});
  EXPECT_THAT(second_root_request.status().code(),
              Eq(absl::StatusCode::kDeadlineExceeded));
  notification_.Notify();
}

TEST_F(HttpRedfishInterfaceTest, CrawlToChassisCollection) {
  auto chassis_collection = intf_->GetRoot()[kRfPropertyChassis];
  EXPECT_THAT(nlohmann::json::parse(chassis_collection.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#ChassisCollection.ChassisCollection",
    "@odata.id": "/redfish/v1/Chassis",
    "@odata.type": "#ChassisCollection.ChassisCollection",
    "Members": [
        {
            "@odata.id": "/redfish/v1/Chassis/chassis"
        }
    ],
    "Members@odata.count": 1,
    "Name": "Chassis Collection"
})json")));
}

TEST_F(HttpRedfishInterfaceTest, CrawlToChassis) {
  auto chassis = intf_->GetRoot()[kRfPropertyChassis][0];
  EXPECT_THAT(nlohmann::json::parse(chassis.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/chassis",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "chassis",
    "Status": {
        "State": "StandbyOffline"
    }
})json")));
}

// Tests timeout can be set for any RedfishVariant. Server request triggered
// from the [] operator will invoke a request that will exceed the timeout.
TEST_F(HttpRedfishInterfaceWithGrpcTest,
       TimeoutForRedfishVariantIterableAccess) {
  // Ensure RedfishVariant for chassis collection is queried correctly first.
  RedfishVariant chassis_collection = intf_->GetRoot()[kRfPropertyChassis];
  EXPECT_THAT(nlohmann::json::parse(chassis_collection.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#ChassisCollection.ChassisCollection",
    "@odata.id": "/redfish/v1/Chassis",
    "@odata.type": "#ChassisCollection.ChassisCollection",
    "Members": [
        {
            "@odata.id": "/redfish/v1/Chassis/chassis"
        }
    ],
    "Members@odata.count": 1,
    "Name": "Chassis Collection"
})json")));
  // Make the server request triggered by the [] operator wait past the timeout.
  server_->AddHttpGetHandler(
      kChassisUri,
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        response->set_code(200);
        // Wait to purposefully exceed the timeout.
        notification_.WaitForNotification();
        return grpc::Status::OK;
      });
  ecclesia::QueryTimeoutManager timeout_mgr(clock_, absl::Milliseconds(500));
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());
  // Set a timeout for the next request made from the [] operator.
  chassis_collection.SetTimeoutManager(&timeout_mgr);
  RedfishVariant chassis_timeout = chassis_collection[0];
  EXPECT_THAT(chassis_timeout.status().code(),
              Eq(absl::StatusCode::kDeadlineExceeded));
  notification_.Notify();
}

TEST_F(HttpRedfishInterfaceWithGrpcTest, GetAndSetTimeoutInRedfishVariant) {
  RedfishVariant root = intf_->GetRoot();
  // Set a timeout for the next request made from the [] operator.
  ecclesia::QueryTimeoutManager timeout_mgr(clock_, absl::Seconds(10));
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());
  root.SetTimeoutManager(&timeout_mgr);
  // Test that timeout is set in the RF Variant.
  clock_.AdvanceTime(absl::Seconds(5));
  std::optional<absl::Duration> get_timeout = root.GetTimeout();
  ASSERT_TRUE(get_timeout.has_value());
  EXPECT_THAT(*get_timeout, Eq(absl::Seconds(5)));
}

TEST_F(HttpRedfishInterfaceTest, GetUri) {
  auto chassis = intf_->UncachedGetUri(kChassisUri);
  EXPECT_THAT(nlohmann::json::parse(chassis.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/chassis",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "chassis",
    "Status": {
        "State": "StandbyOffline"
    }
})json")));
}

TEST_F(HttpRedfishInterfaceWithGrpcTest, UncachedGetUriWithTimeout) {
  // Test that request is successful when a timeout is set.
  ecclesia::QueryTimeoutManager timeout_mgr(clock_, absl::Seconds(1));
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());
  RedfishVariant chassis =
      intf_->UncachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  std::string expected_str = R"json({
      "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
      "@odata.id": "/redfish/v1/Chassis/chassis",
      "@odata.type": "#Chassis.v1_10_0.Chassis",
      "Id": "chassis",
      "Name": "chassis",
      "Status": {
          "State": "StandbyOffline"
      }
  })json";
  EXPECT_THAT(nlohmann::json::parse(chassis.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(std::string(expected_str))));
  // Make server delay response till after timeout.
  server_->AddHttpGetHandler(
      kChassisUri,
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        response->set_json_str(expected_str);
        response->set_code(200);
        notification_.WaitForNotification();
        return grpc::Status::OK;
      });

  RedfishVariant chassis_timeout =
      intf_->UncachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  EXPECT_THAT(chassis_timeout.status().code(),
              Eq(absl::StatusCode::kDeadlineExceeded));
  notification_.Notify();
}

TEST_F(HttpRedfishInterfaceWithGrpcTest,
       UncachedGetUriWithTimeoutMultipleGets) {
  // Test that request is successful when a timeout is set.
  ecclesia::FakeClock clock;
  absl::Duration original_timeout = absl::Seconds(10);
  absl::Duration system_query_response_time = absl::Seconds(1);
  ecclesia::QueryTimeoutManager timeout_mgr(clock, original_timeout);
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());

  // Make server delay response till after timeout for chassis.
  server_->AddHttpGetHandler(
      kChassisUri,
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        response->set_json_str(R"json({
              "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
          })json");
        response->set_code(200);
        notification_.WaitForNotification();
        return grpc::Status::OK;
      });

  // Make server return with simulated time passing of 5 sec for systems query.
  server_->AddHttpGetHandler(
      kSystemUri,
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        clock.AdvanceTime(system_query_response_time);
        response->set_json_str(R"json({
              "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
          })json");
        response->set_code(200);
        return grpc::Status::OK;
      });
  // Make multiple requests that each take 1 sec, there should be no timeout,
  // and the remaining timeout should be updated.
  for (int req_count = 1; req_count <= 5; ++req_count) {
    RedfishVariant chassis_timeout =
        intf_->UncachedGetUri(kSystemUri, {.timeout_manager = &timeout_mgr});
    EXPECT_THAT(chassis_timeout.status(), IsOk());
    EXPECT_THAT(timeout_mgr.GetRemainingTimeout(),
                Eq(original_timeout - system_query_response_time * req_count));
  }
  // The chassis request should make us exceed the timeout.
  RedfishVariant chassis_timeout =
      intf_->UncachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  EXPECT_THAT(chassis_timeout.status().code(),
              Eq(absl::StatusCode::kDeadlineExceeded));
  notification_.Notify();
}

TEST_F(HttpRedfishInterfaceTest, GetUriFragmentString) {
  auto chassis = intf_->UncachedGetUri("/redfish/v1/Chassis/chassis#/Name");
  EXPECT_THAT(chassis.DebugString(), Eq("\"chassis\""));
}

TEST_F(HttpRedfishInterfaceTest, GetUriFragmentObject) {
  auto status = intf_->UncachedGetUri("/redfish/v1/Chassis/chassis#/Status");
  EXPECT_THAT(nlohmann::json::parse(status.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(R"json({
    "State": "StandbyOffline"
})json")));
}

TEST_F(HttpRedfishInterfaceTest, EachTest) {
  std::vector<std::string> names;
  intf_->GetRoot()[kRfPropertyChassis].Each().Do(
      [&names](std::unique_ptr<RedfishObject>& obj) {
        auto name = obj->GetNodeValue<PropertyName>();
        if (name.has_value()) names.push_back(*std::move(name));
        return RedfishIterReturnValue::kContinue;
      });
  EXPECT_THAT(names, ElementsAre("chassis"));
}

TEST_F(HttpRedfishInterfaceTest, ForEachPropertyTest) {
  auto chassis = intf_->UncachedGetUri(kChassisUri);
  std::vector<std::pair<std::string, std::string>> all_properties;
  chassis.AsObject()->ForEachProperty(
      [&all_properties](absl::string_view name, RedfishVariant value) {
        all_properties.push_back(
            std::make_pair(std::string(name), value.DebugString()));
        return RedfishIterReturnValue::kContinue;
      });
  EXPECT_THAT(
      all_properties,
      UnorderedElementsAre(
          std::make_pair("@odata.context",
                         "\"/redfish/v1/$metadata#Chassis.Chassis\""),
          std::make_pair("@odata.id", "\"/redfish/v1/Chassis/chassis\""),
          std::make_pair("@odata.type", "\"#Chassis.v1_10_0.Chassis\""),
          std::make_pair("Id", "\"chassis\""),
          std::make_pair("Name", "\"chassis\""),
          std::make_pair("Status", "{\n \"State\": \"StandbyOffline\"\n}")));
}

TEST_F(HttpRedfishInterfaceTest, ForEachPropertyTestStop) {
  auto chassis = intf_->UncachedGetUri(kChassisUri);
  std::vector<std::pair<std::string, std::string>> all_properties;
  int called = 0;
  chassis.AsObject()->ForEachProperty(
      [&called](absl::string_view name, RedfishVariant value) {
        ++called;
        return RedfishIterReturnValue::kStop;
      });
  EXPECT_THAT(called, Eq(1));
}

TEST_F(HttpRedfishInterfaceTest, CachedGet) {
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // The next GET should hit the cache. called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // After the age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(1));
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithUnsupportedParams) {
  // First, call `GetRoot` to populate supported features.
  // The default mockup root doesn't have `ProtocolFeaturesSupported`,
  // so supported features will be populated with all-disabled.
  RedfishVariant root = intf_->GetRoot();
  ASSERT_TRUE(root.status().ok());

  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource"
  })json");

  // Register a handler for "/my/uri".
  // If params are stripped, the request should be exactly "/my/uri".
  server_->AddHttpGetHandler(
      "/my/uri", [&](ServerRequestInterface* req) -> void {
        called_count++;
        EXPECT_EQ(req->uri_path(), "/my/uri");
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  // Prepare unsupported params
  GetParams params;
  params.expand = RedfishQueryParamExpand(
      {.type = RedfishQueryParamExpand::ExpandType::kBoth, .levels = 1});
  params.top = RedfishQueryParamTop(1);
  params.filter = RedfishQueryParamFilter("Name eq 'MyResource'");

  // Call `CachedGetUri`. It should strip the params because they are not
  // supported.
  auto result = intf_->CachedGetUri("/my/uri", params);
  EXPECT_TRUE(result.status().ok());
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
              Eq(result_json));
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithSupportedParams) {
  // Enable support for all params on the server
  server_->EnableAllParamsGetHandler();

  // Call `GetRoot` to populate supported features (which will now be "all
  // supported").
  RedfishVariant root = intf_->GetRoot();
  ASSERT_TRUE(root.status().ok());

  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource"
  })json");

  // Prepare params.
  GetParams params;
  params.expand = RedfishQueryParamExpand(
      {.type = RedfishQueryParamExpand::ExpandType::kBoth, .levels = 1});
  params.top = RedfishQueryParamTop(1);

  std::string expected_uri = "/my/uri?$top=1&$expand=*($levels=1)";

  server_->AddHttpGetHandler(
      expected_uri, [&](ServerRequestInterface* req) -> void {
        called_count++;
        EXPECT_EQ(req->uri_path(), expected_uri);
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  // Call `CachedGetUri`. It should NOT strip the params.
  auto result = intf_->CachedGetUri("/my/uri", params);
  EXPECT_TRUE(result.status().ok());
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
              Eq(result_json));
}

// Test harness to start a FakeRedfishServer and create a RedfishInterface
// for testing.
class HttpRedfishInterfaceTestCache : public ::testing::Test {
 protected:
  HttpRedfishInterfaceTestCache() {
    server_ = std::make_unique<ecclesia::FakeRedfishServer>(
        "barebones_session_auth/mockup.shar");
    auto config = server_->GetConfig();
    ecclesia::HttpCredential creds;
    auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
        ecclesia::LibCurlProxy::CreateInstance(), creds);
    auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
        std::move(curl_http_client),
        absl::StrFormat("%s:%d", config.hostname, config.port));
    auto cache_factory = [this](RedfishTransport* transport) {
      return TimeBasedCache::CreateDeepCache(transport, absl::Minutes(1),
                                             &clock_);
    };
    intf_ = NewHttpInterface(std::move(transport), cache_factory,
                             RedfishInterface::kTrusted);
  }

  ecclesia::FakeClock clock_;
  std::unique_ptr<ecclesia::FakeRedfishServer> server_;
  std::unique_ptr<RedfishInterface> intf_;
};

TEST_F(HttpRedfishInterfaceTestCache, GetFromDeepCache) {
  int called_count = 0;
  int memory_called_count = 0;
  auto result_json = nlohmann::json::parse(R"(
    {
      "@odata.id": "/redfish/v1/Systems/1",
      "Name": "My System",
      "Processors": [
        {
          "@odata.id": "/redfish/v1/Systems/1/Processors/1",
          "Id": "CPU1",
          "Cores": [
            {
              "@odata.id": "/redfish/v1/Systems/1/Processors/1/Cores/1",
              "Id": "Core1"
            }
          ],
          "Links": {
            "Temperatures": [
              {
                "@odata.id": "/redfish/v1/Systems/1/Processors/1/Temperatures/1",
                "Name": "CPU Temp"
              }
            ]
          }
        }
      ],
      "Memory": {
        "@odata.id": "/redfish/v1/Systems/1/Memory/1",
        "TotalSystemMemoryGiB": 32,
        "MemoryModules": [
          {
            "@odata.id": "/redfish/v1/Systems/1/Memory/1/MemoryModules/1",
            "CapacityMiB": 16384
          }
        ],
        "Assemblies": [
          {
              "@odata.id": "/redfish/v1/Systems/1/Memory/1#/Assemblies/0",
              "@odata.type": "#Assembly.v1_3_0.AssemblyData",
              "Location": {
                  "PartLocation": {
                      "LocationType": "Slot",
                      "ServiceLabel": "CPU0_ANCHORS"
                  }
              },
              "MemberId": "0",
              "Model": "cooler",
              "Name": "CpuCooler0"
          }
        ]
      }
    }
  )");

  auto memory_json = nlohmann::json::parse(R"json({
    "@odata.id": "/redfish/v1/Systems/1/Memory/1",
    "TotalSystemMemoryGiB": 32,
    "MemoryModules": [
      {
        "@odata.id": "/redfish/v1/Systems/1/Memory/1/MemoryModules/1",
        "CapacityMiB": 16384
      }
    ],
    "Assemblies": [
      {
          "@odata.id": "/redfish/v1/Systems/1/Memory/1#/Assemblies/0",
          "@odata.type": "#Assembly.v1_3_0.AssemblyData",
          "Location": {
              "PartLocation": {
                  "LocationType": "Slot",
                  "ServiceLabel": "CPU0_ANCHORS"
              }
          },
          "MemberId": "0",
          "Model": "cooler",
          "Name": "CpuCooler0"
      }
    ]
  })json");

  auto assembly_json = nlohmann::json::parse(R"json({
    "@odata.id": "/redfish/v1/Systems/1/Memory/1#/Assemblies/0",
    "@odata.type": "#Assembly.v1_3_0.AssemblyData",
    "Location": {
        "PartLocation": {
            "LocationType": "Slot",
            "ServiceLabel": "CPU0_ANCHORS"
        }
    },
    "MemberId": "0",
    "Model": "cooler",
    "Name": "CpuCooler0"
  })json");

  server_->AddHttpGetHandler(
      "/redfish/v1/Systems/1", [&](ServerRequestInterface* req) {
        called_count++;
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  server_->AddHttpGetHandler(
      "/redfish/v1/Systems/1/Memory/1", [&](ServerRequestInterface* req) {
        memory_called_count++;
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(memory_json.dump());
        req->Reply();
      });

  // The first GET will return an expanded response which will be cached
  // recursively for all the nested objects.
  {
    auto result = intf_->CachedGetUri("/redfish/v1/Systems/1", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // The next GET of the memory object should hit the cache.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result =
        intf_->CachedGetUri("/redfish/v1/Systems/1/Memory/1", GetParams{});
    EXPECT_THAT(memory_called_count, Eq(0));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(memory_json));
  }

  {
    auto result = intf_->CachedGetUri(
        "/redfish/v1/Systems/1/Memory/1#/Assemblies/0", GetParams{});
    EXPECT_THAT(memory_called_count, Eq(0));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(assembly_json));
  }
}

TEST_F(HttpRedfishInterfaceWithGrpcTest, CachedGetUriWithTimeout) {
  // Ensure CachedGetUri succeeds when timeout is sufficient.
  ecclesia::QueryTimeoutManager timeout_mgr(clock_, absl::Seconds(1));
  ASSERT_THAT(timeout_mgr.StartTiming(), IsOk());
  RedfishVariant chassis =
      intf_->CachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  EXPECT_THAT(nlohmann::json::parse(chassis.DebugString(), nullptr,
                                    /*allow_exceptions=*/false),
              Eq(nlohmann::json::parse(
                  R"json({
                    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
                    "@odata.id": "/redfish/v1/Chassis/chassis",
                    "@odata.type": "#Chassis.v1_10_0.Chassis",
                    "Id": "chassis",
                    "Name": "chassis",
                    "Status": {
                        "State": "StandbyOffline"
                    }
                })json")));
  EXPECT_THAT(chassis.IsFresh(), Eq(CacheState::kIsFresh));
  // Cache should be hit on a second request. CachedGetUri() call with a short
  // timeout should succeed, even though the server is configured to delay the
  // response past the timeout.
  server_->AddHttpGetHandler(
      kChassisUri,
      [&](grpc::ServerContext* context, const ::redfish::v1::Request* request,
          redfish::v1::Response* response) {
        response->set_code(200);
        notification_.WaitForNotification();
        return grpc::Status::OK;
      });
  RedfishVariant chassis_again =
      intf_->CachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  EXPECT_THAT(chassis_again.IsFresh(), Eq(CacheState::kIsCached));
  // Make sure cache is stale.
  clock_.AdvanceTime(cache_duration_);
  RedfishVariant chassis_timeout =
      intf_->CachedGetUri(kChassisUri, {.timeout_manager = &timeout_mgr});
  EXPECT_THAT(chassis_timeout.status().code(),
              Eq(absl::StatusCode::kDeadlineExceeded));
  notification_.Notify();
}

TEST_F(HttpRedfishInterfaceTest, CachedPostWorkWithJson) {
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_EQ(read_request["key1"], 3);
    EXPECT_EQ(read_request["key2"], "some value");
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // The first POST will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // The next POST should hit the cache. called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // After the age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(2));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedPostWorkWithBytes) {
  int called_count = 0;
  const char kTestBytes[8] = {
      0x4d, 0x50, 0x4b, 0x44, 0x30, 0x50, 0x31, 0x35,
  };
  std::string test_bytes_str = "MPKD0P15";
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_EQ(read_request["key1"], 3);
    EXPECT_EQ(read_request["key2"], "some value");
    // Construct the expected response. We don't set any headers here, so
    // the Redfish transport will treat the body as bytes.
    req->WriteResponseBytes(kTestBytes, 8);
    req->Reply();
  });

  // The first POST will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(result.DebugString(), Eq(test_bytes_str));
  }

  // The next POST should hit the cache. called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(result.DebugString(), Eq(test_bytes_str));
  }

  // After the age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(2));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(result.DebugString(), Eq(test_bytes_str));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedPostWorkWithSameUriDifferentPayload) {
  int called_count_1 = 0;
  int called_count_2 = 0;
  auto result_json_1 = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  auto result_json_2 = nlohmann::json::parse(R"json({
    "Id": "2",
    "Name": "MyResource2",
    "Description": "My Test Resource2"
  })json");
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    if (read_request["key"] == 1) {
      req->WriteResponseString(result_json_1.dump());
      called_count_1++;
    } else {
      req->WriteResponseString(result_json_2.dump());
      called_count_2++;
    }
    req->Reply();
  });

  // The first POST with key = 1 will need to hit the backend as the cache is
  // empty.
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
    EXPECT_THAT(called_count_1, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_1));
  }
  // Repeated call will hit cache.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
    EXPECT_THAT(called_count_1, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_1));
  }

  // The next POST with key = 2 will also hit the backend as payload is
  // different from last call.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 2}}, absl::Minutes(1));
    EXPECT_THAT(called_count_2, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_2));
  }
  // Repeated call will hit cache.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 2}}, absl::Minutes(1));
    EXPECT_THAT(called_count_1, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_2));
  }

  // After the age expires, both calls should hit the backend and_count should
  // increase.
  clock_.AdvanceTime(absl::Minutes(2));
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
    EXPECT_THAT(called_count_1, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_1));
  }
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result =
        intf_->CachedPostUri("/my/uri", {{"key", 2}}, absl::Minutes(1));
    EXPECT_THAT(called_count_2, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json_2));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedGetAndPostWorkTogether) {
  int get_called_count = 0;
  auto get_result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/get/uri", [&](ServerRequestInterface* req) {
    get_called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(get_result_json.dump());
    req->Reply();
  });

  int post_called_count = 0;
  auto post_result_json = nlohmann::json::parse(R"json({
    "Id": "2",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpPostHandler("/my/post/uri", [&](ServerRequestInterface* req) {
    post_called_count++;
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_EQ(read_request["key1"], 3);
    EXPECT_EQ(read_request["key2"], "some value");
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(post_result_json.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedGetUri("/my/get/uri", GetParams{});
    EXPECT_THAT(get_called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(get_result_json));
  }

  // The next GET should hit the cache. get_called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedGetUri("/my/get/uri", GetParams{});
    EXPECT_THAT(get_called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(get_result_json));
  }

  // The first POST will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedPostUri("/my/post/uri",
                                       {{"key1", 3}, {"key2", "some value"}},
                                       absl::Minutes(1));
    EXPECT_THAT(post_called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(post_result_json));
  }

  // The next POST should hit the cache. called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedPostUri("/my/post/uri",
                                       {{"key1", 3}, {"key2", "some value"}},
                                       absl::Minutes(1));
    EXPECT_THAT(post_called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(post_result_json));
  }

  // After the age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(2));
  {
    auto result = intf_->CachedGetUri("/my/get/uri", GetParams{});
    EXPECT_THAT(get_called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(get_result_json));
  }
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedPostUri("/my/post/uri",
                                       {{"key1", 3}, {"key2", "some value"}},
                                       absl::Minutes(1));
    EXPECT_THAT(post_called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(post_result_json));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedGetNotWorkWithBytes) {
  int called_count = 0;
  const char kTestBytes[8] = {
      0x4d, 0x50, 0x4b, 0x44, 0x30, 0x50, 0x31, 0x35,
  };
  std::string test_bytes_str = "MPKD0P15";
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    // Construct the expected response. We don't set any headers here, so
    // the Redfish transport will treat the body as bytes.
    req->WriteResponseBytes(kTestBytes, 8);
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(result.DebugString(), Eq(test_bytes_str));
  }

  // Although the cache has not expired, bytes type response will NOT be cached.
  // The next GET will also hit the backend and called_count should increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(result.DebugString(), Eq(test_bytes_str));
  }
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithCodePolicyRefetchesServerError) {
  std::unique_ptr<RedfishInterface> intf = CreateInterfaceWithCodePolicy(
      HttpCodeCachePolicy::kCacheSuccessAndNotFound);
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    if (called_count == 1) {
      req->WriteResponseString(kRedfishErrorBody);
      req->ReplyWithStatus(HTTPStatusCode::ERROR);
      return;
    }
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  RedfishVariant first = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(first.httpcode(), Eq(500));

  // The 500 response is not cached, so the next GET hits the server.
  clock_.AdvanceTime(absl::Seconds(1));
  RedfishVariant second = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(2));
  EXPECT_THAT(second.httpcode(), Eq(200));
  EXPECT_THAT(nlohmann::json::parse(second.DebugString(), nullptr, false),
              Eq(result_json));

  // The 200 response is cached.
  clock_.AdvanceTime(absl::Seconds(1));
  intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(2));
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithCodePolicyRefetchesBadRequest) {
  std::unique_ptr<RedfishInterface> intf = CreateInterfaceWithCodePolicy(
      HttpCodeCachePolicy::kCacheSuccessAndNotFound);
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    if (called_count == 1) {
      req->WriteResponseString(kRedfishErrorBody);
      req->ReplyWithStatus(HTTPStatusCode::BAD_REQUEST);
      return;
    }
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  RedfishVariant first = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(first.httpcode(), Eq(400));

  // The 400 response is not cached, so the next GET hits the server.
  clock_.AdvanceTime(absl::Seconds(1));
  RedfishVariant second = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(2));
  EXPECT_THAT(second.httpcode(), Eq(200));
  EXPECT_THAT(nlohmann::json::parse(second.DebugString(), nullptr, false),
              Eq(result_json));
}

TEST_F(HttpRedfishInterfaceTest, CachedPostWithCodePolicyRefetchesServerError) {
  std::unique_ptr<RedfishInterface> intf = CreateInterfaceWithCodePolicy(
      HttpCodeCachePolicy::kCacheSuccessAndNotFound);
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource"
  })json");
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    if (called_count == 1) {
      req->WriteResponseString(kRedfishErrorBody);
      req->ReplyWithStatus(HTTPStatusCode::ERROR);
      return;
    }
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  RedfishVariant first =
      intf->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(first.httpcode(), Eq(500));

  // The 500 response is not cached, so the next POST hits the server.
  clock_.AdvanceTime(absl::Seconds(1));
  RedfishVariant second =
      intf->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
  EXPECT_THAT(called_count, Eq(2));
  EXPECT_THAT(second.httpcode(), Eq(200));

  // The 200 response is cached.
  clock_.AdvanceTime(absl::Seconds(1));
  intf->CachedPostUri("/my/uri", {{"key", 1}}, absl::Minutes(1));
  EXPECT_THAT(called_count, Eq(2));
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithCodePolicyCachesNotFound) {
  std::unique_ptr<RedfishInterface> intf = CreateInterfaceWithCodePolicy(
      HttpCodeCachePolicy::kCacheSuccessAndNotFound);
  int called_count = 0;
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(kRedfishErrorBody);
    req->ReplyWithStatus(HTTPStatusCode::NOT_FOUND);
  });

  RedfishVariant first = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(first.httpcode(), Eq(404));

  // The 404 response is cached.
  clock_.AdvanceTime(absl::Seconds(1));
  RedfishVariant second = intf->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(second.httpcode(), Eq(404));
}

TEST_F(HttpRedfishInterfaceTest,
       DeepCacheWithCodePolicySkipsNestedObjectsOfServerError) {
  constexpr absl::string_view kParentUri = "/redfish/v1/Chassis";
  constexpr absl::string_view kChildUri = "/redfish/v1/Chassis/child";
  auto config = server_->GetConfig();
  auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
      ecclesia::LibCurlProxy::CreateInstance(), ecclesia::HttpCredential());
  auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
      std::move(curl_http_client),
      absl::StrFormat("%s:%d", config.hostname, config.port));
  auto cache_factory = [this](RedfishTransport* transport) {
    return std::make_unique<ecclesia::TimeBasedCache>(
        transport, &clock_, absl::Minutes(1), std::nullopt,
        /*deep_cache=*/true, /*enable_blocklist=*/true,
        HttpCodeCachePolicy::kCacheSuccessAndNotFound);
  };
  std::unique_ptr<RedfishInterface> intf = NewHttpInterface(
      std::move(transport), cache_factory, RedfishInterface::kTrusted);

  server_->AddHttpGetHandler(
      std::string(kParentUri), [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json child;
        child["@odata.id"] = kChildUri;
        child["Id"] = "child";
        nlohmann::json parent;
        parent["Members"] = nlohmann::json::array({child});
        req->WriteResponseString(parent.dump());
        req->ReplyWithStatus(HTTPStatusCode::ERROR);
      });
  int child_called_count = 0;
  server_->AddHttpGetHandler(
      std::string(kChildUri), [&](ServerRequestInterface* req) {
        child_called_count++;
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json child;
        child["@odata.id"] = kChildUri;
        child["Id"] = "child";
        req->WriteResponseString(child.dump());
        req->Reply();
      });

  RedfishVariant parent = intf->CachedGetUri(kParentUri, GetParams{});
  EXPECT_THAT(parent.httpcode(), Eq(500));

  // Nested objects of the 500 response are not deep cached, so the child GET
  // hits the server.
  RedfishVariant child = intf->CachedGetUri(kChildUri, GetParams{});
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(child.httpcode(), Eq(200));
}

TEST_F(HttpRedfishInterfaceTest, CachedGetCachesServerErrorByDefault) {
  int called_count = 0;
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    if (called_count == 1) {
      req->WriteResponseString(kRedfishErrorBody);
      req->ReplyWithStatus(HTTPStatusCode::ERROR);
      return;
    }
    req->WriteResponseString(R"json({"Id": "1"})json");
    req->Reply();
  });

  RedfishVariant first = intf_->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(first.httpcode(), Eq(500));

  // With the default HttpCodeCachePolicy::kCacheAll, the 500 response is
  // served from the cache.
  clock_.AdvanceTime(absl::Seconds(1));
  RedfishVariant second = intf_->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(called_count, Eq(1));
  EXPECT_THAT(second.httpcode(), Eq(500));
}

TEST_F(HttpRedfishInterfaceTest, CachedPostOnlyFirstCallDurationIsValid) {
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_EQ(read_request["key1"], 3);
    EXPECT_EQ(read_request["key2"], "some value");
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // The first POST will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // The next POST should hit the cache. called_count should not increase.
  // Use a different duration to try to shorten expiration time.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Seconds(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // After the second time duration expires and before the first time duration
  // expires, the cache is still valid as only the duration of first call
  // counts.
  clock_.AdvanceTime(absl::Seconds(30));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }

  // // After the true age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(1));
  {
    auto result = intf_->CachedPostUri(
        "/my/uri", {{"key1", 3}, {"key2", "some value"}}, absl::Minutes(1));
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
  }
}

TEST_F(HttpRedfishInterfaceTest, GetWithExpand) {
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    req->OverwriteResponseHeader("OData-Version", "4.0");
    SetContentType(req, "application/json");
    // Reply will redirect the chassis
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v2/Chassis"
              },
              "FakeItemWithoutId": {},
              "ProtocolFeaturesSupported": {
                "ExpandQuery": {
                  "ExpandAll": true,
                  "Levels": true,
                  "Links": true,
                  "MaxLevels": 6,
                  "NoLinks": true
                }
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  int called_chassis_expanded_count = 0;
  server_->AddHttpGetHandler("/redfish/v2/Chassis?$expand=*($levels=1)",
                             [&](ServerRequestInterface* req) {
                               SetContentType(req, "application/json");
                               req->OverwriteResponseHeader("OData-Version",
                                                            "4.0");
                               called_chassis_expanded_count++;
                               req->WriteResponseString(R"json({})json");
                               req->Reply();
                             });
  int called_fake_item_expanded_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1/FakeItemWithoutId?$expand=.($levels=1)",
      [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        called_fake_item_expanded_count++;
        req->WriteResponseString(R"json({})json");
        req->Reply();
      });

  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  redfish_object->Get(
      "Chassis", {.expand = RedfishQueryParamExpand(
                      {.type = RedfishQueryParamExpand::kBoth, .levels = 1})});
  EXPECT_EQ(called_chassis_expanded_count, 1);
  redfish_object->Get("FakeItemWithoutId",
                      {.expand = RedfishQueryParamExpand({.levels = 1})});
  EXPECT_EQ(called_fake_item_expanded_count, 1);
}

TEST_F(HttpRedfishInterfaceTest, GetWithoutExpand) {
  int called_expanded_count = 0;
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v1/Chassis"
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis", [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(R"json({})json");
        req->Reply();
      });
  server_->AddHttpGetHandler("/redfish/v1/Chassis?$expand=.($levels=1)",
                             [&](ServerRequestInterface* req) {
                               SetContentType(req, "application/json");
                               req->OverwriteResponseHeader("OData-Version",
                                                            "4.0");
                               called_expanded_count++;
                               req->WriteResponseString(R"json({})json");
                               req->Reply();
                             });
  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  redfish_object->Get("Chassis",
                      {.expand = RedfishQueryParamExpand({.levels = 1})});
  EXPECT_EQ(called_expanded_count, 0);
}

TEST_F(HttpRedfishInterfaceTest, GetUriWithoutExpand) {
  int called_expanded_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1", [&](ServerRequestInterface* req) -> void {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json reply = nlohmann::json::parse(R"json({
          "@odata.id": "/redfish/v1",
          "Chassis": {
            "@odata.id": "/redfish/v1/Chassis"
          }
        })json");
        req->WriteResponseString(reply.dump());
        req->Reply();
      });
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis", [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(R"json({})json");
        req->Reply();
      });
  server_->AddHttpGetHandler("/redfish/v1/Chassis?$expand=.($levels=1)",
                             [&](ServerRequestInterface* req) -> void {
                               SetContentType(req, "application/json");
                               req->OverwriteResponseHeader("OData-Version",
                                                            "4.0");
                               called_expanded_count++;
                               req->WriteResponseString(R"json({})json");
                               req->Reply();
                             });

  // Bootstrap the interface to populate features (which will say "no expand").
  intf_->GetRoot();

  // Call `GetUri` with expand. It should be stripped.
  intf_->UncachedGetUri("/redfish/v1/Chassis",
                        {.expand = RedfishQueryParamExpand({.levels = 1})});

  EXPECT_EQ(called_expanded_count, 0);
}

TEST_F(HttpRedfishInterfaceTest, GetUriForcefullyWithoutExpand) {
  int called_expanded_count = 0;

  // Register /redfish/v1 that ADVERTISES expand support.
  server_->AddHttpGetHandler(
      "/redfish/v1", [&](ServerRequestInterface* req) -> void {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json reply = nlohmann::json::parse(R"json({
          "@odata.id": "/redfish/v1",
          "ProtocolFeaturesSupported": {
            "ExpandQuery": {
              "ExpandAll": true,
              "Levels": true,
              "Links": true,
              "MaxLevels": 6,
              "NoLinks": true
            }
          },
          "Chassis": {
            "@odata.id": "/redfish/v1/Chassis"
          }
        })json");
        req->WriteResponseString(reply.dump());
        req->Reply();
      });
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis", [&](ServerRequestInterface* req) -> void {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(R"json({})json");
        req->Reply();
      });
  server_->AddHttpGetHandler("/redfish/v1/Chassis?$expand=.($levels=1)",
                             [&](ServerRequestInterface* req) {
                               SetContentType(req, "application/json");
                               req->OverwriteResponseHeader("OData-Version",
                                                            "4.0");
                               called_expanded_count++;
                               req->WriteResponseString(R"json({})json");
                               req->Reply();
                             });

  // Construct a `RedfishInterface` with expand disabled forcefully.
  std::unique_ptr<RedfishTransport> transport =
      server_->RedfishClientTransport();
  std::unique_ptr<RedfishInterface> intf = NewHttpInterfaceWithoutExpand(
      std::move(transport), NullCache::Create, RedfishInterface::kTrusted);

  // Bootstrap the interface. It will fetch /redfish/v1, see expand support,
  // but clear it because it is a no-expand interface.
  intf->GetRoot();

  // Call `GetUri` with expand on the no-expand interface. It should be
  // stripped.
  intf->UncachedGetUri("/redfish/v1/Chassis",
                       {.expand = RedfishQueryParamExpand({.levels = 1})});

  EXPECT_EQ(called_expanded_count, 0);
}

TEST_F(HttpRedfishInterfaceTest, GetWithFilter) {
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    req->OverwriteResponseHeader("OData-Version", "4.0");
    SetContentType(req, "application/json");
    // Reply will redirect the chassis
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v1/Chassis"
              },
              "ProtocolFeaturesSupported": {
                "FilterQuery": true
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  int called_chassis_filter_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis?$filter=expression",
      [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        called_chassis_filter_count++;
        req->WriteResponseString(R"json({"@odata.id": "uri"})json");
        req->Reply();
      });
  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  RedfishQueryParamFilter filter("expression");
  RedfishVariant chassis_variant =
      redfish_object->Get("Chassis", {.filter = filter});
  EXPECT_EQ(called_chassis_filter_count, 1);
}

TEST_F(HttpRedfishInterfaceTest, GetWithoutFilter) {
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v1/Chassis"
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  int called_chassis_filter_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis?$filter=expression",
      [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        called_chassis_filter_count++;
        req->WriteResponseString(R"json({"@odata.id": "uri"})json");
        req->Reply();
      });
  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  RedfishQueryParamFilter filter("expression");
  RedfishVariant chassis_variant =
      redfish_object->Get("Chassis", {.filter = filter});
  EXPECT_EQ(called_chassis_filter_count, 0);
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithOperator) {
  int parent_called_count = 0;
  int child_called_count = 0;
  auto json_parent = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource",
    "Reference": { "@odata.id": "/my/other/uri" }
  })json");
  auto json_child = nlohmann::json::parse(R"json({
    "Id": "2",
    "Name": "MyOtherResource",
    "Description": "My Other Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    parent_called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(json_parent.dump());
    req->Reply();
  });
  server_->AddHttpGetHandler("/my/other/uri", [&](ServerRequestInterface* req) {
    child_called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(json_child.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  auto parent = intf_->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(parent_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(parent.DebugString(), nullptr, false),
              Eq(json_parent));

  // Get the child, cache is empty and will increment the child's handler once.
  auto child = parent["Reference"];
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(child.DebugString(), nullptr, false),
              Eq(json_child));

  // Getting the parent again should retrieve the cached result.
  auto parent2 = intf_->CachedGetUri("/my/uri", GetParams{});
  EXPECT_THAT(parent_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(parent2.DebugString(), nullptr, false),
              Eq(json_parent));

  // Getting the child again should hit the cache.
  auto child2 = parent2["Reference"];
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(child2.DebugString(), nullptr, false),
              Eq(json_child));

  // Getting the child directly should still hit the cache.
  auto direct_child = intf_->CachedGetUri("/my/other/uri", GetParams{});
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(direct_child.DebugString(), nullptr, false),
              Eq(json_child));

  // Advance time and ensure this invalidates the cache and refetches the URI.
  clock_.AdvanceTime(absl::Seconds(1) + absl::Minutes(1));
  auto child3 = parent2["Reference"];
  EXPECT_THAT(child_called_count, Eq(2));
  EXPECT_THAT(nlohmann::json::parse(child3.DebugString(), nullptr, false),
              Eq(json_child));
}

TEST_F(HttpRedfishInterfaceTest, CachedGetWithIterable) {
  int parent_called_count = 0;
  int child_called_count = 0;
  auto json_parent = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#ChassisCollection.ChassisCollection",
    "@odata.id": "/redfish/v1/Chassis",
    "@odata.type": "#ChassisCollection.ChassisCollection",
    "Members": [
        {
            "@odata.id": "/redfish/v1/Chassis/chassis"
        }
    ],
    "Members@odata.count": 1,
    "Name": "Chassis Collection"
  })json");
  auto json_child = nlohmann::json::parse(R"json({
    "Id": "2",
    "Name": "MyOtherResource",
    "Description": "My Other Test Resource"
  })json");
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis", [&](ServerRequestInterface* req) {
        parent_called_count++;
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(json_parent.dump());
        req->Reply();
      });
  server_->AddHttpGetHandler(kChassisUri, [&](ServerRequestInterface* req) {
    child_called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(json_child.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  auto parent = intf_->CachedGetUri("/redfish/v1/Chassis", GetParams{});
  EXPECT_THAT(parent_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(parent.DebugString(), nullptr, false),
              Eq(json_parent));

  // Get the child, cache is empty and will increment the child's handler once.
  auto parent_as_iterable = parent.AsIterable();
  ASSERT_TRUE(parent_as_iterable);
  auto child = (*parent_as_iterable)[0];
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(child.DebugString(), nullptr, false),
              Eq(json_child));

  // Getting the child again should retrieve the cached result.
  auto child2 = (*parent_as_iterable)[0];
  EXPECT_THAT(child_called_count, Eq(1));
  EXPECT_THAT(nlohmann::json::parse(child2.DebugString(), nullptr, false),
              Eq(json_child));

  // Getting the child with freshness=kRequired should increment the child's
  // handler once more .
  auto parent_as_iterable_with_freshness =
      parent.AsIterable(RedfishVariant::IterableMode::kAllowExpand,
                        {.freshness = GetParams::Freshness::kRequired});
  ASSERT_TRUE(parent_as_iterable_with_freshness);
  auto child3 = (*parent_as_iterable_with_freshness)[0];
  EXPECT_THAT(child_called_count, Eq(2));
  EXPECT_THAT(nlohmann::json::parse(child3.DebugString(), nullptr, false),
              Eq(json_child));
}

TEST_F(HttpRedfishInterfaceTest, GetFreshWithGetMethod) {
  int child_called_count = 0;
  auto json_parent = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource",
    "Reference": { "@odata.id": "/my/other/uri" }
  })json");
  auto json_child = nlohmann::json::parse(R"json({
    "Id": "2",
    "Name": "MyOtherResource",
    "Description": "My Other Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(json_parent.dump());
    req->Reply();
  });
  server_->AddHttpGetHandler("/my/other/uri", [&](ServerRequestInterface* req) {
    child_called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(json_child.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  auto parent = intf_->CachedGetUri("/my/uri", GetParams{}).AsObject();
  // Get the child, cache is empty and will increment the child's handler once.
  // Send read to cache the data
  parent->Get("Reference");
  EXPECT_THAT(child_called_count, Eq(1));
  // Read with default parameters + any freshness. Cache should be used.
  parent->Get("Reference");
  parent->Get("Reference",
              GetParams{.freshness = GetParams::Freshness::kOptional});
  EXPECT_THAT(child_called_count, Eq(1));
  // Read with freshness set to kRequired. Cache should be ignored.
  parent->Get("Reference",
              GetParams{.freshness = GetParams::Freshness::kRequired});
  EXPECT_THAT(child_called_count, Eq(2));
  // Validate that kRequired freshness also updated the cache
  parent->Get("Reference",
              GetParams{.freshness = GetParams::Freshness::kOptional});
  EXPECT_THAT(child_called_count, Eq(2));
}

TEST_F(HttpRedfishInterfaceTest, EnsureFreshPayloadDoesNotDoubleGet) {
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.id": "/my/uri",
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));

    // Converting to object and checking for freshness should not hit backend
    // again. called_count should not increase.
    auto obj = result.AsObject();
    ASSERT_TRUE(obj);
    auto new_obj = obj->EnsureFreshPayload();
    ASSERT_TRUE(new_obj.ok());
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT((*new_obj)->DebugString(), Eq(obj->DebugString()));
  }

  // The next GET should hit the cache. called_count should not increase.
  clock_.AdvanceTime(absl::Seconds(1));
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
    // Converting to object and checking for freshness should cause a new
    // fetch from the backend. called_count should increase.
    auto obj = result.AsObject();
    ASSERT_TRUE(obj);
    auto new_obj = obj->EnsureFreshPayload();
    ASSERT_TRUE(new_obj.ok());
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT((*new_obj)->DebugString(), Eq(obj->DebugString()));
  }

  // After the age expires, called_count should increase.
  clock_.AdvanceTime(absl::Minutes(1));
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(3));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));

    // Converting to object and checking for freshness should not hit backend
    // again. called_count should not increase.
    auto obj = result.AsObject();
    ASSERT_TRUE(obj);
    auto new_obj = obj->EnsureFreshPayload();
    ASSERT_TRUE(new_obj.ok());
    EXPECT_THAT(called_count, Eq(3));
    EXPECT_THAT((*new_obj)->DebugString(), Eq(obj->DebugString()));
  }
}
TEST_F(HttpRedfishInterfaceTest, EnsureFreshPayloadDoesNotDoubleGetUncached) {
  int called_count = 0;
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.id": "/my/uri",
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    called_count++;
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // The first GET will need to hit the backend as the cache is empty.
  {
    auto result = intf_->CachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
    // Converting to object and checking for freshness should not hit backend
    // again. called_count should not increase.
    auto obj = result.AsObject();
    ASSERT_TRUE(obj);
    auto new_obj = obj->EnsureFreshPayload();
    ASSERT_TRUE(new_obj.ok());
    EXPECT_THAT(called_count, Eq(1));
    EXPECT_THAT((*new_obj)->DebugString(), Eq(obj->DebugString()));
  }

  // The next GET is explicitly uncached. called_count should increase.
  {
    auto result = intf_->UncachedGetUri("/my/uri", GetParams{});
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT(nlohmann::json::parse(result.DebugString(), nullptr, false),
                Eq(result_json));
    // Converting to object and checking for freshness should not hit backend
    // again. called_count should not increase.
    auto obj = result.AsObject();
    ASSERT_TRUE(obj);
    auto new_obj = obj->EnsureFreshPayload();
    ASSERT_TRUE(new_obj.ok());
    EXPECT_THAT(called_count, Eq(2));
    EXPECT_THAT((*new_obj)->DebugString(), Eq(obj->DebugString()));
  }
}
TEST_F(HttpRedfishInterfaceTest, EnsureFreshPayloadFailsWithNoOdataId) {
  auto result_json = nlohmann::json::parse(R"json({
    "Id": "1",
    "Name": "MyResource",
    "Description": "My Test Resource With no @odata.id property"
  })json");
  server_->AddHttpGetHandler("/my/uri", [&](ServerRequestInterface* req) {
    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString(result_json.dump());
    req->Reply();
  });

  // First GET primes the cache.
  auto result1 = intf_->CachedGetUri("/my/uri", GetParams{});
  // Second GET returns the cached copy.
  auto result2 = intf_->CachedGetUri("/my/uri", GetParams{});
  auto obj = result2.AsObject();
  ASSERT_TRUE(obj);
  auto new_obj = obj->EnsureFreshPayload();
  EXPECT_FALSE(new_obj.ok());
}

TEST_F(HttpRedfishInterfaceTest, PostHandler) {
  bool called = false;
  server_->AddHttpPostHandler("/my/uri", [&](ServerRequestInterface* req) {
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_THAT(read_request, Eq(nlohmann::json::parse(
                                  R"json({
  "int": 1,
  "string": "hello",
  "char": "hi",
  "bool": true,
  "double": 3.14,
  "list": [
    1,
    "string",
    [ "nested", "list" ],
    { "nested": "obj" }
  ],
  "obj": {
    "obj_int": 2,
    "obj_string": "goodbye",
    "obj_char": "bye",
    "obj_bool": false,
    "obj_double": 6.28,
    "obj_list": [
      2,
      "string",
      [ "nested", "list" ],
      { "nested": "obj" }
    ],
    "obj_obj": {
      "nested": 3
    }
  }
})json",
                                  /*cb=*/nullptr, /*exceptions=*/false)));
    called = true;

    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString("{}");
    req->Reply();
  });

  constexpr char kHi[] = "hi";
  constexpr char kBye[] = "bye";
  auto result = intf_->PostUri(
      "/my/uri",
      {{"int", 1},
       {"string", "hello"},
       {"char", kHi},
       {"bool", true},
       {"double", 3.14},
       {"list",
        RedfishInterface::ListValue{
            .items = {1, "string",
                      RedfishInterface::ListValue{.items = {"nested", "list"}},
                      RedfishInterface::ObjectValue{
                          .items = {{"nested", "obj"}}}}}},
       {"obj",
        RedfishInterface::ObjectValue{
            .items = {{"obj_int", 2},
                      {"obj_string", "goodbye"},
                      {"obj_char", kBye},
                      {"obj_bool", false},
                      {"obj_double", 6.28},
                      {"obj_list",
                       RedfishInterface::ListValue{
                           .items = {2, "string",
                                     RedfishInterface::ListValue{
                                         .items = {"nested", "list"}},
                                     RedfishInterface::ObjectValue{
                                         .items = {{"nested", "obj"}}}}}},
                      {"obj_obj", RedfishInterface::ObjectValue{
                                      .items = {{"nested", 3}}}}}}}});
  EXPECT_TRUE(called);
}

TEST_F(HttpRedfishInterfaceTest, DeleteHandler) {
  auto result_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#Chassis.Chassis",
    "@odata.id": "/redfish/v1/Chassis/1",
    "@odata.type": "#Chassis.v1_10_0.Chassis",
    "Id": "chassis",
    "Name": "Name",
    "Status": {
        "State": "StandbyOffline"
    }
})json");
  bool called = false;
  server_->AddHttpDeleteHandler(
      "/redfish/v1/Chassis/1",
      [&](::tensorflow::serving::net_http::ServerRequestInterface* req) {
        called = true;
        // Construct the success message.
        ::tensorflow::serving::net_http::SetContentType(req,
                                                        "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(result_json.dump());
        req->Reply();
      });

  RedfishVariant result = intf_->DeleteUri("/redfish/v1/Chassis/1", "");
  ASSERT_TRUE(called);
  EXPECT_THAT(result.httpcode(), Eq(200));
  EXPECT_THAT(result.httpheaders().value(),
              testing::Contains(testing::Pair("OData-Version", "4.0")));
  ASSERT_TRUE(result.status().ok()) << result.status().message();
}

TEST_F(HttpRedfishInterfaceTest, PatchHandler) {
  bool called = false;
  server_->AddHttpPatchHandler("/my/uri", [&](ServerRequestInterface* req) {
    int64_t size;
    auto buf = req->ReadRequestBytes(&size);
    ASSERT_THAT(size, Gt(0));
    auto read_request = nlohmann::json::parse(
        absl::string_view(buf.get(), size), /*cb=*/nullptr,
        /*allow_exceptions=*/false);
    ASSERT_FALSE(read_request.is_discarded());
    EXPECT_THAT(read_request, Eq(nlohmann::json::parse(
                                  R"json({
  "int": 1,
  "string": "hello",
  "char": "hi",
  "bool": true,
  "double": 3.14,
  "list": [
    1,
    "string",
    [ "nested", "list" ],
    { "nested": "obj" }
  ],
  "obj": {
    "obj_int": 2,
    "obj_string": "goodbye",
    "obj_char": "bye",
    "obj_bool": false,
    "obj_double": 6.28,
    "obj_list": [
      2,
      "string",
      [ "nested", "list" ],
      { "nested": "obj" }
    ],
    "obj_obj": {
      "nested": 3
    }
  }
})json",
                                  /*cb=*/nullptr, /*exceptions=*/false)));
    called = true;

    SetContentType(req, "application/json");
    req->OverwriteResponseHeader("OData-Version", "4.0");
    req->WriteResponseString("{}");
    req->Reply();
  });

  constexpr char kHi[] = "hi";
  constexpr char kBye[] = "bye";
  auto result = intf_->PatchUri(
      "/my/uri",
      {{"int", 1},
       {"string", "hello"},
       {"char", kHi},
       {"bool", true},
       {"double", 3.14},
       {"list",
        RedfishInterface::ListValue{
            .items = {1, "string",
                      RedfishInterface::ListValue{.items = {"nested", "list"}},
                      RedfishInterface::ObjectValue{
                          .items = {{"nested", "obj"}}}}}},
       {"obj",
        RedfishInterface::ObjectValue{
            .items = {{"obj_int", 2},
                      {"obj_string", "goodbye"},
                      {"obj_char", kBye},
                      {"obj_bool", false},
                      {"obj_double", 6.28},
                      {"obj_list",
                       RedfishInterface::ListValue{
                           .items = {2, "string",
                                     RedfishInterface::ListValue{
                                         .items = {"nested", "list"}},
                                     RedfishInterface::ObjectValue{
                                         .items = {{"nested", "obj"}}}}}},
                      {"obj_obj", RedfishInterface::ObjectValue{
                                      .items = {{"nested", 3}}}}}}}});
  EXPECT_TRUE(called);
}

TEST_F(HttpRedfishInterfaceTest, PutUriWorks) {
  server_->AddHttpPutHandler(
      "/my/uri/object", [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString("{}");
        req->Reply();
      });

  EXPECT_THAT(intf_->PutUri("/my/uri/object", "test").status(), IsOk());
  EXPECT_THAT(intf_->PutUri("/my/uri/object", {{"", ""}}).status(), IsOk());
}

TEST_F(HttpRedfishInterfaceTest, GetUnresolvedNavigationProperty) {
  auto return_json = nlohmann::json::parse(R"json({
    "@odata.context": "/redfish/v1/$metadata#ChassisCollection.ChassisCollection",
    "@odata.id": "/redfish/v1/Chassis",
    "@odata.type": "#ChassisCollection.ChassisCollection",
    "Members": [
        {
            "@odata.id": "/redfish/v1/Chassis/chassis"
        }
    ],
    "Members@odata.count": 1,
    "Name": "Chassis Collection"
  })json");

  auto result_json = nlohmann::json::parse(R"json({
    "@odata.id": "/redfish/v1/Chassis/chassis"
  })json");

  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis", [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        req->WriteResponseString(return_json.dump());
        req->Reply();
      });

  auto result = intf_->CachedGetUri("/redfish/v1/Chassis", GetParams{});
  std::unique_ptr<RedfishObject> obj =
      (*result.AsIterable(RedfishVariant::IterableMode::kDisableAutoResolve))[0]
          .AsObject();
  EXPECT_THAT(obj->GetContentAsJson(), Eq(result_json));
  std::optional<std::string> odata_id = obj->GetNodeValue<PropertyOdataId>();
  ASSERT_TRUE(odata_id.has_value());
  EXPECT_EQ(kChassisUri, odata_id.value());
}

TEST_F(HttpRedfishInterfaceTest, SubscribeReturnsUnimplementedError) {
  EXPECT_THAT(intf_->Subscribe(
                  "", [](const RedfishVariant&) {}, [](const absl::Status&) {}),
              ecclesia::IsStatusUnimplemented());
}

TEST_F(HttpRedfishInterfaceTest, GetWithTopSkip) {
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    req->OverwriteResponseHeader("OData-Version", "4.0");
    SetContentType(req, "application/json");
    // Reply will redirect the chassis
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v1/Chassis"
              },
              "ProtocolFeaturesSupported": {
                "TopSkipQuery": true
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  int called_top_skip_query_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis?$top=1111", [&](ServerRequestInterface* req) {
        req->OverwriteResponseHeader("OData-Version", "4.0");
        SetContentType(req, "application/json");
        called_top_skip_query_count++;
        auto reply = nlohmann::json::parse(
            R"json({
              "@odata.id": "/redfish/v1/Chassis",
              "Sensors": {
                "@odata.id": "/redfish/v1/Chassis/Sensors"
              }
            })json");
        req->WriteResponseString(reply.dump());
        req->Reply();
      });
  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  RedfishQueryParamTop top(1111);
  RedfishVariant chassis_variant = redfish_object->Get("Chassis", {.top = top});
  EXPECT_EQ(called_top_skip_query_count, 1);
}

TEST_F(HttpRedfishInterfaceTest, GetWithoutTopSkip) {
  server_->AddHttpGetHandler("/redfish/v1", [&](ServerRequestInterface* req) {
    req->OverwriteResponseHeader("OData-Version", "4.0");
    SetContentType(req, "application/json");
    // Reply will redirect the chassis
    auto reply = nlohmann::json::parse(
        R"json({
              "@odata.id": "/redfish/v1",
              "Chassis": {
                "@odata.id": "/redfish/v1/Chassis"
              }
            })json");
    req->WriteResponseString(reply.dump());
    req->Reply();
  });
  int called_top_query_count = 0;
  server_->AddHttpGetHandler(
      "/redfish/v1/Chassis?$top=1111", [&](ServerRequestInterface* req) {
        req->OverwriteResponseHeader("OData-Version", "4.0");
        SetContentType(req, "application/json");
        called_top_query_count++;
        auto reply = nlohmann::json::parse(
            R"json({
              "@odata.id": "/redfish/v1/Chassis",
              "Sensors": {
                "@odata.id": "/redfish/v1/Chassis/Sensors"
              }
            })json");
        req->WriteResponseString(reply.dump());
        req->Reply();
      });
  auto redfish_object = intf_->GetRoot().AsObject();
  ASSERT_NE(redfish_object, nullptr);
  RedfishQueryParamTop top(1111);
  RedfishVariant chassis_variant = redfish_object->Get("Chassis", {.top = top});
  EXPECT_EQ(called_top_query_count, 0);
}

TEST_F(HttpRedfishInterfaceTest, HttpRedfishInterfaceIsNotStaticInterface) {
  EXPECT_THAT(intf_->IsStaticInterface(), Eq(false));
}

TEST_F(HttpRedfishInterfaceTest, LogServiceCacheBlocklist) {
  constexpr absl::string_view kLogEntriesPath =
      "/redfish/v1/Managers/bmc/LogServices/Journal/Entries";
  int call_count = 0;

  server_->AddHttpGetHandler(
      std::string(kLogEntriesPath), [&](ServerRequestInterface* req) {
        call_count++;
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json entry;
        entry["@odata.id"] = absl::StrCat(kLogEntriesPath, "/", call_count);
        entry["Id"] = absl::StrCat(call_count);
        req->WriteResponseString(entry.dump());
        req->Reply();
      });

  // Default cache has blocklist enabled.
  // First call, should call server.
  intf_->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(1));
  // Second call, should also call server as LogServices are not cached.
  intf_->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(2));

  // Advance time, still should not cache.
  clock_.AdvanceTime(absl::Seconds(10));
  intf_->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(3));

  // Create a new interface with blocklist disabled.
  auto config = server_->GetConfig();
  ecclesia::HttpCredential creds;
  auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
      ecclesia::LibCurlProxy::CreateInstance(), creds);
  auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
      std::move(curl_http_client),
      absl::StrFormat("%s:%d", config.hostname, config.port));
  auto cache_factory = [this](RedfishTransport* transport) {
    return std::make_unique<ecclesia::TimeBasedCache>(
        transport, &clock_, absl::Minutes(1), std::nullopt, false,
        /*enable_blocklist=*/false);
  };
  auto intf_no_blocklist = NewHttpInterface(std::move(transport), cache_factory,
                                            RedfishInterface::kTrusted);

  call_count = 0;
  // First call, should call server.
  intf_no_blocklist->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(1));
  // Second call, should hit cache.
  intf_no_blocklist->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(1));

  // Advance time beyond cache duration, should call server.
  clock_.AdvanceTime(absl::Minutes(2));
  intf_no_blocklist->CachedGetUri(kLogEntriesPath);
  EXPECT_THAT(call_count, Eq(2));
}

TEST_F(HttpRedfishInterfaceTest, DeepCacheLogServiceCacheBlocklist) {
  constexpr absl::string_view kSystemPath = "/redfish/v1/Systems/1";
  constexpr absl::string_view kLogServicesPath =
      "/redfish/v1/Systems/1/LogServices";

  server_->AddHttpGetHandler(
      std::string(kSystemPath), [&](ServerRequestInterface* req) {
        SetContentType(req, "application/json");
        req->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json system = {{"@odata.id", kSystemPath},
                                 {"LogServices",
                                  {{"@odata.id", kLogServicesPath},
                                   {"Description", "Logs"},
                                   {"Status", {{"State", "Enabled"}}}}}};
        req->WriteResponseString(system.dump());
        req->Reply();
      });

  // Create a deep cache interface with blocklist enabled.
  auto config = server_->GetConfig();
  ecclesia::HttpCredential creds;
  auto curl_http_client = std::make_unique<ecclesia::CurlHttpClient>(
      ecclesia::LibCurlProxy::CreateInstance(), creds);
  auto transport = ecclesia::HttpRedfishTransport::MakeNetwork(
      std::move(curl_http_client),
      absl::StrFormat("%s:%d", config.hostname, config.port));

  TimeBasedCache* raw_cache = nullptr;
  auto cache_factory = [&](RedfishTransport* transport) {
    auto cache = std::make_unique<ecclesia::TimeBasedCache>(
        transport, &clock_, absl::Minutes(1), std::nullopt,
        /*deep_cache=*/true, /*enable_blocklist=*/true);
    raw_cache = cache.get();
    return cache;
  };
  auto intf_deep_cache = NewHttpInterface(std::move(transport), cache_factory,
                                          RedfishInterface::kTrusted);

  // Query the parent resource.
  intf_deep_cache->CachedGetUri(kSystemPath);

  // Verify cache size.
  // /redfish/v1 and kSystemPath should be cached. kLogServicesPath should be
  // skipped by blocklist.
  ASSERT_NE(raw_cache, nullptr);
  EXPECT_THAT(raw_cache->GetGetCacheSize(), Eq(2));
}

// Holds a test RedfishInterface alongside a non-owning pointer to its
// underlying TimeBasedCache. `raw_cache` is owned by `intf` and remains valid
// only while `intf` is alive.
struct CachedInterface {
  std::unique_ptr<RedfishInterface> intf;
  TimeBasedCache* raw_cache = nullptr;
};

// Constructs a RedfishInterface backed by a non-deep TimeBasedCache and
// returns the interface together with a non-owning pointer to the cache.
// `clock` must outlive the returned `CachedInterface`.
CachedInterface MakeTimeBasedCachedInterface(const FakeRedfishServer& server,
                                             const FakeClock& clock,
                                             bool enable_blocklist) {
  FakeRedfishServer::Config config = server.GetConfig();
  HttpCredential creds;
  auto curl_http_client =
      std::make_unique<CurlHttpClient>(LibCurlProxy::CreateInstance(), creds);
  std::unique_ptr<RedfishTransport> transport =
      HttpRedfishTransport::MakeNetwork(
          std::move(curl_http_client),
          absl::StrFormat("%s:%d", config.hostname, config.port));
  auto cache = std::make_unique<TimeBasedCache>(
      transport.get(), &clock, absl::Minutes(1), std::nullopt,
      /*deep_cache=*/false, enable_blocklist);
  TimeBasedCache* raw_cache = cache.get();
  std::unique_ptr<RedfishInterface> intf = NewHttpInterface(
      std::move(transport), std::move(cache), RedfishInterface::kTrusted);
  return {.intf = std::move(intf), .raw_cache = raw_cache};
}

// Registers a GET handler on `server` for `path` that increments `call_count`
// and serves a distinct JSON entry on each request. `call_count` must outlive
// all requests handled by `server`.
void AddCountingGetHandler(FakeRedfishServer& server, absl::string_view path,
                           int& call_count) {
  server.AddHttpGetHandler(
      std::string(path), [path_str = std::string(path),
                          &call_count](ServerRequestInterface* request) {
        ++call_count;
        SetContentType(request, "application/json");
        request->OverwriteResponseHeader("OData-Version", "4.0");
        nlohmann::json entry;
        entry["@odata.id"] = absl::StrCat(path_str, "/", call_count);
        entry["Id"] = absl::StrCat(call_count);
        request->WriteResponseString(entry.dump());
        request->Reply();
      });
}

TEST_F(HttpRedfishInterfaceTest, UncachedGetLogServiceCacheBlocklistEnabled) {
  constexpr absl::string_view kLogEntriesPath =
      "/redfish/v1/Managers/bmc/LogServices/Journal/Entries";
  constexpr absl::string_view kSystemPath = "/redfish/v1/Systems/1";
  int call_count = 0;
  AddCountingGetHandler(*server_, kLogEntriesPath, call_count);
  server_->AddHttpGetHandlerWithOwnedData(
      std::string(kSystemPath),
      R"json({"@odata.id": "/redfish/v1/Systems/1", "Id": "1"})json");

  CachedInterface cached =
      MakeTimeBasedCachedInterface(*server_, clock_, /*enable_blocklist=*/true);
  const std::size_t initial_cache_size = cached.raw_cache->GetGetCacheSize();

  // Default Relevance::kRelevant on a blocklisted path must bypass get_cache_.
  EXPECT_THAT(cached.intf->UncachedGetUri(kLogEntriesPath).status(), IsOk());
  EXPECT_THAT(call_count, Eq(1));
  EXPECT_THAT(cached.raw_cache->GetGetCacheSize(), Eq(initial_cache_size));

  EXPECT_THAT(cached.intf->UncachedGetUri(kLogEntriesPath).status(), IsOk());
  EXPECT_THAT(call_count, Eq(2));
  EXPECT_THAT(cached.raw_cache->GetGetCacheSize(), Eq(initial_cache_size));

  // Non-blocklisted path with default Relevance::kRelevant is still inserted.
  EXPECT_THAT(cached.intf->UncachedGetUri(kSystemPath).status(), IsOk());
  EXPECT_THAT(cached.raw_cache->GetGetCacheSize(), Eq(initial_cache_size + 1));
}

TEST_F(HttpRedfishInterfaceTest, UncachedGetLogServiceCacheBlocklistDisabled) {
  constexpr absl::string_view kLogEntriesPath =
      "/redfish/v1/Managers/bmc/LogServices/Journal/Entries";
  int call_count = 0;
  AddCountingGetHandler(*server_, kLogEntriesPath, call_count);

  CachedInterface cached = MakeTimeBasedCachedInterface(
      *server_, clock_, /*enable_blocklist=*/false);
  const std::size_t initial_cache_size = cached.raw_cache->GetGetCacheSize();

  // Explicit Relevance::kNotRelevant bypasses get_cache_ even without
  // blocklist.
  EXPECT_THAT(
      cached.intf
          ->UncachedGetUri(
              kLogEntriesPath,
              {.relevance =
                   RedfishCachedGetterInterface::Relevance::kNotRelevant})
          .status(),
      IsOk());
  EXPECT_THAT(call_count, Eq(1));
  EXPECT_THAT(cached.raw_cache->GetGetCacheSize(), Eq(initial_cache_size));

  // Default Relevance::kRelevant inserts into get_cache_ when blocklist is off.
  EXPECT_THAT(cached.intf->UncachedGetUri(kLogEntriesPath).status(), IsOk());
  EXPECT_THAT(call_count, Eq(2));
  EXPECT_THAT(cached.raw_cache->GetGetCacheSize(), Eq(initial_cache_size + 1));
}

}  // namespace
}  // namespace ecclesia
