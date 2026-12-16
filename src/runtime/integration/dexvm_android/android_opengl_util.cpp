/**
 ** Copyright 2007, The Android Open Source Project
 **
 ** Licensed under the Apache License, Version 2.0 (the "License");
 ** you may not use this file except in compliance with the License.
 ** You may obtain a copy of the License at
 **
 **     http://www.apache.org/licenses/LICENSE-2.0
 **
 ** Unless required by applicable law or agreed to in writing, software
 ** distributed under the License is distributed on an "AS IS" BASIS,
 ** WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 ** See the License for the specific language governing permissions and
 ** limitations under the License.
 */

#include "catalog.h"
#include "poly_clip.h"
#include "ogplay/gles/etc1_codec.h"
#include "ogplay/runtime/dexvm/nio_buffer_access.h"
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>

namespace ogplay::runtime::android_intrinsics {
namespace {
using Call = dx::IntrinsicContext;
using Value = dx::VmValue;
constexpr auto kNative = dx::kAccPublic | dx::kAccStatic | dx::kAccNative;

[[noreturn]] void Invalid(const char* message) {
    throw dx::VmJavaThrow{"Ljava/lang/IllegalArgumentException;", message};
}

JniSize CheckArray(Call& call, std::size_t index, std::int64_t count) {
    const auto array = call.arguments[index].ref;
    if (!array.IsValid()) Invalid("array == null");
    const auto offset = call.arguments[index + 1].AsInt();
    if (offset < 0) Invalid("offset < 0");
    const auto length = call.vm.Model().ArrayLength(array) - offset;
    if (length < count) Invalid("length - offset < n");
    return length;
}

template <class T>
T* Elements(Call& c, std::size_t i) {
    auto bytes = c.vm.Model().PrimitiveArrayBytes(c.arguments[i].ref);
    return reinterpret_cast<T*>(bytes.data()) + c.arguments[i + 1].AsInt();
}

void mx4transform(float x, float y, float z, float w, const float* pM, float* pDest) {
    pDest[0] = pM[0 + 4 * 0] * x + pM[0 + 4 * 1] * y + pM[0 + 4 * 2] * z + pM[0 + 4 * 3] * w;
    pDest[1] = pM[1 + 4 * 0] * x + pM[1 + 4 * 1] * y + pM[1 + 4 * 2] * z + pM[1 + 4 * 3] * w;
    pDest[2] = pM[2 + 4 * 0] * x + pM[2 + 4 * 1] * y + pM[2 + 4 * 2] * z + pM[2 + 4 * 3] * w;
    pDest[3] = pM[3 + 4 * 0] * x + pM[3 + 4 * 1] * y + pM[3 + 4 * 2] * z + pM[3 + 4 * 3] * w;
}

inline float distance2(float x, float y, float z) {
    return x * x + y * y + z * z;
}

inline float distance(float x, float y, float z) {
    return sqrtf(distance2(x, y, z));
}

static void normalizePlane(float* p) {
    float rdist = 1.0f / distance(p[0], p[1], p[2]);
    for (int i = 0; i < 4; i++) {
        p[i] *= rdist;
    }
}

static inline float dot3(float x0, float y0, float z0, float x1, float y1, float z1) {
    return x0 * x1 + y0 * y1 + z0 * z1;
}

static inline float signedDistance(const float* pPlane, float x, float y, float z) {
    return dot3(pPlane[0], pPlane[1], pPlane[2], x, y, z) + pPlane[3];
}

// Return true if the sphere intersects or is inside the frustum

static bool sphereHitsFrustum(const float* pFrustum, const float* pSphere) {
    float x = pSphere[0];
    float y = pSphere[1];
    float z = pSphere[2];
    float negRadius = -pSphere[3];
    for (int i = 0; i < 6; i++, pFrustum += 4) {
        if (signedDistance(pFrustum, x, y, z) <= negRadius) {
            return false;
        }
    }
    return true;
}

static void computeFrustum(const float* m, float* f) {
    float m3 = m[3];
    float m7 = m[7];
    float m11 = m[11];
    float m15 = m[15];
    // right
    f[0] = m3 - m[0];
    f[1] = m7 - m[4];
    f[2] = m11 - m[8];
    f[3] = m15 - m[12];
    normalizePlane(f);
    f += 4;

    // left
    f[0] = m3 + m[0];
    f[1] = m7 + m[4];
    f[2] = m11 + m[8];
    f[3] = m15 + m[12];
    normalizePlane(f);
    f += 4;

    // top
    f[0] = m3 - m[1];
    f[1] = m7 - m[5];
    f[2] = m11 - m[9];
    f[3] = m15 - m[13];
    normalizePlane(f);
    f += 4;

    // bottom
    f[0] = m3 + m[1];
    f[1] = m7 + m[5];
    f[2] = m11 + m[9];
    f[3] = m15 + m[13];
    normalizePlane(f);
    f += 4;

    // far
    f[0] = m3 - m[2];
    f[1] = m7 - m[6];
    f[2] = m11 - m[10];
    f[3] = m15 - m[14];
    normalizePlane(f);
    f += 4;

    // near
    f[0] = m3 + m[2];
    f[1] = m7 + m[6];
    f[2] = m11 + m[10];
    f[3] = m15 + m[14];
    normalizePlane(f);
}

Value BoundingSphere(Call& c) {
    const auto available = CheckArray(c, 0, 0);
    CheckArray(c, 3, 4);
    const auto positionsCount = c.arguments[2].AsInt();
    if (positionsCount < 1) Invalid("positionsCount < 1");
    // API 19 omitted the length check for the requested XYZ triples.
    if (3LL * positionsCount > available) Invalid("length - offset < n");
    const float* pSrc = Elements<float>(c, 0);

    // find bounding box
    float x0 = *pSrc++;
    float x1 = x0;
    float y0 = *pSrc++;
    float y1 = y0;
    float z0 = *pSrc++;
    float z1 = z0;

    for (int i = 1; i < positionsCount; i++) {
        {
            float x = *pSrc++;
            if (x < x0) {
                x0 = x;
            } else if (x > x1) {
                x1 = x;
            }
        }
        {
            float y = *pSrc++;
            if (y < y0) {
                y0 = y;
            } else if (y > y1) {
                y1 = y;
            }
        }
        {
            float z = *pSrc++;
            if (z < z0) {
                z0 = z;
            } else if (z > z1) {
                z1 = z;
            }
        }
    }

    // Because we know our input meshes fit pretty well into bounding boxes,
    // just take the diagonal of the box as defining our sphere.
    float* pSphere = Elements<float>(c, 3);
    float dx = x1 - x0;
    float dy = y1 - y0;
    float dz = z1 - z0;
    *pSphere++ = x0 + dx * 0.5f;
    *pSphere++ = y0 + dy * 0.5f;
    *pSphere++ = z0 + dz * 0.5f;
    *pSphere++ = distance(dx, dy, dz) * 0.5f;

    return Value::Void();
}

Value CullSpheres(Call& c) {
    const auto count = c.arguments[4].AsInt(), capacity = c.arguments[7].AsInt();
    CheckArray(c, 0, 16);
    CheckArray(c, 2, 4LL * count);
    CheckArray(c, 5, capacity);
    float frustum[24];
    computeFrustum(Elements<float>(c, 0), frustum);
    int hits = 0;
    for (int i = 0; i < count; ++i) {
        if (sphereHitsFrustum(frustum, Elements<float>(c, 2) + 4 * i)) {
            if (hits < capacity) Elements<std::int32_t>(c, 5)[hits] = i;
            ++hits;
        }
    }
    return Value::Int(hits);
}

Value VisibilityTest(Call& c) {
    CheckArray(c, 0, 16);
    const auto length = CheckArray(c, 2, 0);
    const auto available = CheckArray(c, 4, 0);
    auto count = c.arguments[6].AsInt();
    if (available < count) Invalid("length < offset + indexCount");
    if (count < 3) return Value::Int(0);
    // Ignore a trailing incomplete triangle before scanning or fetching indices.
    count -= count % 3;
    const auto* indices = Elements<std::uint16_t>(c, 4);
    int low = 65536, high = -1;
    for (int i = 0; i < count; ++i) {
        const int index = indices[i];
        low = std::min(low, index);
        high = std::max(high, index);
    }
    // API 19 checked only the start of the final vertex, not all three coordinates.
    if ((high + 1LL) * 3 > length) return Value::Int(-1);
    std::unique_ptr<ClipVertex[]> transformed(new (std::nothrow) ClipVertex[static_cast<std::size_t>(high - low + 1)]);
    if (!transformed) return Value::Int(-2);
    const auto* matrix = Elements<float>(c, 0);
    const auto* position = Elements<float>(c, 2) + 3 * low;
    for (int i = low; i <= high; ++i, position += 3)
        mx4transform(position[0], position[1], position[2], 1.f, matrix,
                     transformed[static_cast<std::size_t>(i - low)].data());
    for (int i = 0; i < count; i += 3) {
        std::array<ClipVertex, 3> triangle;
        for (std::size_t j = 0; j < 3; ++j)
            triangle[j] = transformed[static_cast<std::size_t>(indices[static_cast<std::size_t>(i) + j] - low)];
        const auto result = ClipTriangle(triangle);
        if (result) return Value::Int(result);
    }
    return Value::Int(0);
}

namespace codec = ogplay::gles::etc1;

struct Buffer {
    dx::NioBufferAccess& access;
    dx::NioBufferView view;
    std::uint64_t remaining;

    Buffer(Call& c, std::size_t i, const char* name) : access(c.vm.Buffers()) {
        const auto ref = c.arguments[i].ref;
        if (!ref.IsValid()) Invalid(name);
        view = access.Read(ref, false);
        if (!view.direct) Invalid(name);
        remaining = static_cast<std::uint64_t>(view.limit - view.position) << view.element_size_shift;
    }

    std::span<std::byte> bytes(bool write) {
        const auto offset = static_cast<std::uint64_t>(view.position) << view.element_size_shift;
        if (offset + remaining > UINT32_MAX) Invalid("buffer byte range");
        return access.Bytes(view, static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(remaining), write);
    }
};

Value Block(Call& c, bool encode) {
    const auto mask = encode ? c.arguments[1].AsInt() : 0;
    if (mask < 0 || mask > 15) Invalid("validPixelMask");
    Buffer in(c, 0, "in");
    Buffer out(c, encode ? 2 : 1, "out");
    if (encode) {
        if (in.remaining < 48) Invalid("in's remaining data < DECODED_BLOCK_SIZE");
        if (out.remaining < 8) Invalid("out's remaining data < ENCODED_BLOCK_SIZE");
        codec::EncodeBlock(in.bytes(false), static_cast<std::uint32_t>(mask), out.bytes(true));
    } else {
        if (in.remaining < 8) Invalid("in's remaining data < ENCODED_BLOCK_SIZE");
        if (out.remaining < 48) Invalid("out's remaining data < DECODED_BLOCK_SIZE");
        codec::DecodeBlock(in.bytes(false), out.bytes(true));
    }
    return Value::Void();
}

Value Image(Call& c, bool encode) {
    const std::size_t i = encode ? 1 : 2;
    const auto w = c.arguments[i].AsInt(), h = c.arguments[i + 1].AsInt(), size = c.arguments[i + 2].AsInt(),
               stride = c.arguments[i + 3].AsInt();
    if (size < 2 || size > 3) Invalid("pixelSize must be 2 or 3");
    Buffer in(c, 0, "in");
    Buffer out(c, encode ? 5 : 1, "out");
    const auto pixels = encode ? in.remaining : out.remaining;
    const auto encoded = encode ? out.remaining : in.remaining;
    const auto pixel_error = encode ? "in's remaining data < image size" : "out's remaining data < image size";
    const auto encoded_error =
        encode ? "out's remaining data < encoded image size" : "in's remaining data < encoded image size";
    if (w < 0 || h < 0 || stride < 0) Invalid(pixel_error);
    const auto width = static_cast<std::uint32_t>(w), height = static_cast<std::uint32_t>(h),
               pixel = static_cast<std::uint32_t>(size), pitch = static_cast<std::uint32_t>(stride);
    const auto required = codec::RequiredSize(width, height, pixel, pitch);
    // Retain the stride * height check and also cover the last row and all padded blocks.
    const bool short_pixels = pixels < static_cast<std::uint64_t>(pitch) * height || pixels < required.pixels;
    if (!encode && encoded < required.encoded) Invalid(encoded_error);
    if (short_pixels) Invalid(pixel_error);
    if (encode && encoded < required.encoded) Invalid(encoded_error);
    if (w && h) {
        const auto operation = encode ? codec::EncodeImage : codec::DecodeImage;
        operation(in.bytes(false), out.bytes(true), width, height, pixel, pitch);
    }
    return Value::Void();
}

auto Header(Call& c, bool write = false) {
    Buffer header(c, 0, "header");
    if (header.remaining < 16) Invalid("header's remaining data < ETC_PKM_HEADER_SIZE");
    return header.bytes(write);
}
}  // namespace

Decl Declare_android_opengl_Matrix_Natives() {
    auto builder = dx::IntrinsicClassBuilder::Class("Landroid/opengl/Matrix;");
    builder.MergesBootClass();
    constexpr auto flags = dx::kAccPublic | dx::kAccStatic | dx::kAccNative;
    const auto multiply = [](dx::IntrinsicContext& call, bool vector) {
        auto& model = call.vm.Model();
        CheckArray(call, 0, vector ? 4 : 16);
        CheckArray(call, 2, 16);
        CheckArray(call, 4, vector ? 4 : 16);

        const auto data = [&](std::size_t index) {
            return model.PrimitiveArrayBytes(call.arguments[index].ref).data() +
                   static_cast<std::size_t>(call.arguments[index + 1].AsInt()) * sizeof(float);
        };
        auto* result = data(0);
        const auto* lhs = data(2);
        const auto* rhs = data(4);
        const auto read = [](const std::byte* bytes, std::size_t index) {
            float value;
            std::memcpy(&value, bytes + index * sizeof(float), sizeof(value));
            return value;
        };
        // API 19 mx4transform takes the vector by value and writes each row immediately.
        if (vector) {
            const float x = read(rhs, 0), y = read(rhs, 1), z = read(rhs, 2), w = read(rhs, 3);
            for (std::size_t row = 0; row < 4; ++row) {
                const float value =
                    read(lhs, row) * x + read(lhs, row + 4) * y + read(lhs, row + 8) * z + read(lhs, row + 12) * w;
                std::memcpy(result + row * sizeof(float), &value, sizeof(value));
            }
        } else {
            // Commit one column at a time, including when the arrays overlap.
            for (std::size_t base = 0; base < 16; base += 4) {
                float column[4];
                const float first = read(rhs, base);
                for (std::size_t row = 0; row < 4; ++row)
                    column[row] = read(lhs, row) * first;
                for (std::size_t k = 1; k < 4; ++k) {
                    const float factor = read(rhs, base + k);
                    for (std::size_t row = 0; row < 4; ++row)
                        column[row] += read(lhs, 4 * k + row) * factor;
                }
                std::memcpy(result + base * sizeof(float), column, sizeof(column));
            }
        }
        return dx::VmValue::Void();
    };
    builder.StaticMethod(
        "multiplyMM", "([FI[FI[FI)V", [multiply](dx::IntrinsicContext& call) { return multiply(call, false); }, flags);
    builder.StaticMethod(
        "multiplyMV", "([FI[FI[FI)V", [multiply](dx::IntrinsicContext& call) { return multiply(call, true); }, flags);
    return std::move(builder).Build();
}

Decl Declare_android_opengl_Visibility_Natives() {
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/opengl/Visibility;");
    b.MergesBootClass();
    b.StaticMethod("computeBoundingSphere", "([FII[FI)V", BoundingSphere, kNative);
    b.StaticMethod("frustumCullSpheres", "([FI[FII[III)I", CullSpheres, kNative);
    b.StaticMethod("visibilityTest", "([FI[FI[CII)I", VisibilityTest, kNative);
    return std::move(b).Build();
}

Decl Declare_android_opengl_ETC1_Natives() {
    auto b = dx::IntrinsicClassBuilder::Class("Landroid/opengl/ETC1;");
    b.MergesBootClass();
    b.StaticMethod(
        "encodeBlock", "(Ljava/nio/Buffer;ILjava/nio/Buffer;)V", [](Call& c) { return Block(c, true); }, kNative);
    b.StaticMethod(
        "decodeBlock", "(Ljava/nio/Buffer;Ljava/nio/Buffer;)V", [](Call& c) { return Block(c, false); }, kNative);
    b.StaticMethod(
        "getEncodedDataSize", "(II)I",
        [](Call& c) {
            return Value::Int(
                std::bit_cast<std::int32_t>(codec::EncodedDataSize(c.arguments[0].cat1, c.arguments[1].cat1)));
        },
        kNative);
    b.StaticMethod(
        "encodeImage", "(Ljava/nio/Buffer;IIIILjava/nio/Buffer;)V", [](Call& c) { return Image(c, true); }, kNative);
    b.StaticMethod(
        "decodeImage", "(Ljava/nio/Buffer;Ljava/nio/Buffer;IIII)V", [](Call& c) { return Image(c, false); }, kNative);
    b.StaticMethod(
        "formatHeader", "(Ljava/nio/Buffer;II)V",
        [](Call& c) {
            codec::FormatHeader(Header(c, true), c.arguments[1].cat1, c.arguments[2].cat1);
            return Value::Void();
        },
        kNative);
    b.StaticMethod(
        "isValid", "(Ljava/nio/Buffer;)Z", [](Call& c) { return Value::Int(codec::IsValid(Header(c))); }, kNative);
    b.StaticMethod(
        "getWidth", "(Ljava/nio/Buffer;)I",
        [](Call& c) { return Value::Int(static_cast<std::int32_t>(codec::Width(Header(c)))); }, kNative);
    b.StaticMethod(
        "getHeight", "(Ljava/nio/Buffer;)I",
        [](Call& c) { return Value::Int(static_cast<std::int32_t>(codec::Height(Header(c)))); }, kNative);
    return std::move(b).Build();
}
}  // namespace ogplay::runtime::android_intrinsics
