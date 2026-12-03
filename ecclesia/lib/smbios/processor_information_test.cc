/*
 * Copyright 2026 Google LLC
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

#include "ecclesia/lib/smbios/processor_information.h"

#include <cstdint>
#include <optional>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "ecclesia/lib/smbios/reader.h"

namespace ecclesia {
namespace {

using ::testing::AllOf;
using ::testing::Eq;
using ::testing::Field;
using ::testing::Optional;

// Manufacturer strings matching the existing ProcessorInformation dispatchers.
constexpr absl::string_view kPrimaryManufacturer = "Intel(R) Corporation";
constexpr absl::string_view kSecondaryManufacturer =
    "Advanced Micro Devices, Inc.";
constexpr absl::string_view kUnknownManufacturer = "Unknown Vendor";
constexpr absl::string_view kSocketDesignation = "CPU0";

// SMBIOS Type 4 (Processor Information) header and field constants.
constexpr uint8_t kSmbiosTypeProcessorInformation = 0x04;
constexpr uint8_t kProcessorInfoBaseLength = 0x1A;  // 26 bytes (pre-v2.1)
constexpr uint8_t kSocketDesignationStringNum = 0x01;
constexpr uint8_t kCentralProcessorType = 0x03;
constexpr uint8_t kProcessorFamilyOther = 0x01;
constexpr uint8_t kManufacturerStringNum = 0x02;
constexpr uint8_t kStatusPopulatedEnabled = 0x41;

// CPUID leaf 1 EAX bitfield masks, shifts, and boundary values.
constexpr uint32_t kNibbleMask = 0x0F;
constexpr uint32_t kProcessorTypeMask = 0x03;
constexpr uint32_t kByteMask = 0xFF;
constexpr int kModelShift = 4;
constexpr int kFamilyIdShift = 8;
constexpr int kProcessorTypeShift = 12;
constexpr int kModelExtShift = 16;
constexpr int kFamilyIdExtShift = 20;

constexpr uint8_t kExtendedFamilyEscape = 0x0F;
constexpr uint8_t kBaseFamily06 = 0x06;
constexpr uint8_t kZeroExtendedFamily = 0x00;
constexpr uint8_t kMaxExtendedFamilyId = 0xFF;
constexpr uint8_t kMaxNibbleValue = 0x0F;
constexpr uint8_t kProcessorTypeDefault = 0x00;
constexpr uint8_t kProcessorTypeSecondary = 0x01;

// Encodes CPUID leaf 1 EAX fields into a 32-bit processor signature.
constexpr uint32_t EncodeCpuidLeaf1Eax(
    uint8_t family_id, uint8_t family_id_ext, uint8_t model, uint8_t model_ext,
    uint8_t stepping_id, uint8_t processor_type = kProcessorTypeDefault) {
  return (static_cast<uint32_t>(stepping_id) & kNibbleMask) |
         ((static_cast<uint32_t>(model) & kNibbleMask) << kModelShift) |
         ((static_cast<uint32_t>(family_id) & kNibbleMask) << kFamilyIdShift) |
         ((static_cast<uint32_t>(processor_type) & kProcessorTypeMask)
          << kProcessorTypeShift) |
         ((static_cast<uint32_t>(model_ext) & kNibbleMask) << kModelExtShift) |
         (static_cast<uint32_t>(family_id_ext) << kFamilyIdExtShift);
}

// Builds a synthetic SMBIOS Type 4 (Processor Information) table entry.
std::vector<uint8_t> BuildProcessorSmbiosTable(absl::string_view manufacturer,
                                               uint32_t processor_id_low) {
  std::vector<uint8_t> table(kProcessorInfoBaseLength, 0x00);
  table[0] = kSmbiosTypeProcessorInformation;
  table[1] = kProcessorInfoBaseLength;
  table[4] = kSocketDesignationStringNum;
  table[5] = kCentralProcessorType;
  table[6] = kProcessorFamilyOther;
  table[7] = kManufacturerStringNum;

  // Little-endian lower 32 bits of Processor ID (CPUID leaf 1 EAX).
  table[8] = static_cast<uint8_t>(processor_id_low & kByteMask);
  table[9] = static_cast<uint8_t>((processor_id_low >> 8) & kByteMask);
  table[10] = static_cast<uint8_t>((processor_id_low >> 16) & kByteMask);
  table[11] = static_cast<uint8_t>((processor_id_low >> 24) & kByteMask);
  table[24] = kStatusPopulatedEnabled;

  // Unformed strings section: string 1 = socket, string 2 = manufacturer.
  table.insert(table.end(), kSocketDesignation.begin(),
               kSocketDesignation.end());
  table.push_back('\0');
  table.insert(table.end(), manufacturer.begin(), manufacturer.end());
  table.push_back('\0');
  table.push_back('\0');  // End-of-structure double-null terminator.
  return table;
}

TEST(ProcessorInformationTest, ExtendedFamilyAddsExtendedFamilyId) {
  constexpr uint8_t kExtendedFamilyOffset = 0x04;
  constexpr uint8_t kBaseModel = 0x01;
  constexpr uint8_t kExtendedModel = 0x00;
  constexpr uint8_t kStepping = 0x00;
  constexpr int kExpectedFamily = 0x13;
  constexpr int kExpectedModel = 0x01;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kPrimaryManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kExtendedFamilyEscape,
                          /*family_id_ext=*/kExtendedFamilyOffset,
                          /*model=*/kBaseModel, /*model_ext=*/kExtendedModel,
                          /*stepping_id=*/kStepping,
                          /*processor_type=*/kProcessorTypeDefault));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(processors[0].GetSignature(),
              Optional(AllOf(Field(&CpuSignature::vendor, kPrimaryManufacturer),
                             Field(&CpuSignature::type, kProcessorTypeDefault),
                             Field(&CpuSignature::family, kExpectedFamily),
                             Field(&CpuSignature::model, kExpectedModel),
                             Field(&CpuSignature::stepping, kStepping))));
}

TEST(ProcessorInformationTest, MaxExtendedFamily) {
  constexpr int kExpectedMaxFamily = 0x10E;
  constexpr int kExpectedMaxModel = 0xFF;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kPrimaryManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kExtendedFamilyEscape,
                          /*family_id_ext=*/kMaxExtendedFamilyId,
                          /*model=*/kMaxNibbleValue,
                          /*model_ext=*/kMaxNibbleValue,
                          /*stepping_id=*/kMaxNibbleValue,
                          /*processor_type=*/kProcessorTypeSecondary));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(
      processors[0].GetSignature(),
      Optional(AllOf(Field(&CpuSignature::vendor, kPrimaryManufacturer),
                     Field(&CpuSignature::type, kProcessorTypeSecondary),
                     Field(&CpuSignature::family, kExpectedMaxFamily),
                     Field(&CpuSignature::model, kExpectedMaxModel),
                     Field(&CpuSignature::stepping, kMaxNibbleValue))));
}

TEST(ProcessorInformationTest, BaseFamily06CombinesExtendedModel) {
  constexpr uint8_t kBaseModel = 0x05;
  constexpr uint8_t kExtendedModel = 0x05;
  constexpr uint8_t kStepping = 0x07;
  constexpr int kExpectedModel = 0x55;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kPrimaryManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kBaseFamily06,
                          /*family_id_ext=*/kZeroExtendedFamily,
                          /*model=*/kBaseModel, /*model_ext=*/kExtendedModel,
                          /*stepping_id=*/kStepping));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(processors[0].GetSignature(),
              Optional(AllOf(Field(&CpuSignature::vendor, kPrimaryManufacturer),
                             Field(&CpuSignature::type, kProcessorTypeDefault),
                             Field(&CpuSignature::family, kBaseFamily06),
                             Field(&CpuSignature::model, kExpectedModel),
                             Field(&CpuSignature::stepping, kStepping))));
}

TEST(ProcessorInformationTest, SecondaryVendorExtendedFamilyAddsExtendedId) {
  constexpr uint8_t kExtendedFamilyOffset = 0x0A;
  constexpr uint8_t kBaseModel = 0x01;
  constexpr uint8_t kExtendedModel = 0x01;
  constexpr uint8_t kStepping = 0x01;
  constexpr int kExpectedFamily = 0x19;
  constexpr int kExpectedModel = 0x11;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kSecondaryManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kExtendedFamilyEscape,
                          /*family_id_ext=*/kExtendedFamilyOffset,
                          /*model=*/kBaseModel, /*model_ext=*/kExtendedModel,
                          /*stepping_id=*/kStepping));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(
      processors[0].GetSignature(),
      Optional(AllOf(Field(&CpuSignature::vendor, kSecondaryManufacturer),
                     Field(&CpuSignature::family, kExpectedFamily),
                     Field(&CpuSignature::model, kExpectedModel),
                     Field(&CpuSignature::stepping, kStepping))));
}

TEST(ProcessorInformationTest, SecondaryVendorBaseFamilyIgnoresExtendedFields) {
  constexpr uint8_t kIgnoredExtendedFamily = 0x02;
  constexpr uint8_t kBaseModel = 0x08;
  constexpr uint8_t kIgnoredExtendedModel = 0x03;
  constexpr uint8_t kStepping = 0x01;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kSecondaryManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kBaseFamily06,
                          /*family_id_ext=*/kIgnoredExtendedFamily,
                          /*model=*/kBaseModel,
                          /*model_ext=*/kIgnoredExtendedModel,
                          /*stepping_id=*/kStepping));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(
      processors[0].GetSignature(),
      Optional(AllOf(Field(&CpuSignature::vendor, kSecondaryManufacturer),
                     Field(&CpuSignature::family, kBaseFamily06),
                     Field(&CpuSignature::model, kBaseModel),
                     Field(&CpuSignature::stepping, kStepping))));
}

TEST(ProcessorInformationTest, UnknownManufacturerReturnsNullopt) {
  constexpr uint8_t kExtendedFamilyOffset = 0x04;
  constexpr uint8_t kBaseModel = 0x01;
  constexpr uint8_t kExtendedModel = 0x00;
  constexpr uint8_t kStepping = 0x00;

  std::vector<uint8_t> table = BuildProcessorSmbiosTable(
      kUnknownManufacturer,
      EncodeCpuidLeaf1Eax(/*family_id=*/kExtendedFamilyEscape,
                          /*family_id_ext=*/kExtendedFamilyOffset,
                          /*model=*/kBaseModel, /*model_ext=*/kExtendedModel,
                          /*stepping_id=*/kStepping));
  SmbiosReader reader(table);
  std::vector<ProcessorInformation> processors = reader.GetAllProcessors();
  ASSERT_EQ(processors.size(), 1);

  EXPECT_THAT(processors[0].GetSignature(), Eq(std::nullopt));
}

}  // namespace
}  // namespace ecclesia
