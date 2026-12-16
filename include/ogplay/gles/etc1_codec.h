// Copyright 2009 Google Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once
#include <cstdint>
#include <span>

namespace ogplay::gles::etc1 {
using Input = std::span<const std::byte>;
using Output = std::span<std::byte>;
void EncodeBlock(Input in, std::uint32_t mask, Output out);
void DecodeBlock(Input in, Output out);
std::uint32_t EncodedDataSize(std::uint32_t width, std::uint32_t height);

struct ImageSize {
    std::uint64_t pixels, encoded;
};

ImageSize RequiredSize(std::uint32_t width, std::uint32_t height, std::uint32_t pixel_size, std::uint32_t stride);
void EncodeImage(Input in, Output out, std::uint32_t width, std::uint32_t height, std::uint32_t pixel_size,
                 std::uint32_t stride);
void DecodeImage(Input in, Output out, std::uint32_t width, std::uint32_t height, std::uint32_t pixel_size,
                 std::uint32_t stride);
void FormatHeader(Output header, std::uint32_t width, std::uint32_t height);
bool IsValid(Input header);
std::uint32_t Width(Input header);
std::uint32_t Height(Input header);
}  // namespace ogplay::gles::etc1
