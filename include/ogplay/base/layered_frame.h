#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace ogplay::base {

// Whole pixels, right and bottom exclusive.
struct LayerRect final {
    int left{}, top{}, right{}, bottom{};

    [[nodiscard]] int Width() const { return right - left; }

    [[nodiscard]] int Height() const { return bottom - top; }

    [[nodiscard]] bool Empty() const { return right <= left || bottom <= top; }

    auto operator<=>(const LayerRect&) const = default;
};

[[nodiscard]] LayerRect Intersect(LayerRect a, LayerRect b);

// One producer's immutable RGBA8 picture and where it goes.
struct FrameLayer final {
    std::uint64_t producer{};  // stable across frames, so a renderer can keep the producer's texture
    std::shared_ptr<const std::vector<std::uint8_t>> rgba8;
    std::uint32_t width{}, height{};
    LayerRect frame;                 // frame pixels the whole picture is stretched over
    LayerRect crop;                  // the shown part, relative to `frame`
    std::vector<LayerRect> holes{};  // relative to `frame`: what lies below shows through
    float alpha{1};
    bool opaque{};         // picture alpha is ignored
    bool solid{};          // picture alpha is 255 everywhere
    bool premultiplied{};  // ignored for opaque pictures

    // The frame pixels this layer draws, without overlap.
    [[nodiscard]] std::vector<LayerRect> Regions(std::uint32_t frame_width, std::uint32_t frame_height) const;
};

// The layers of one presented frame, bottom first over opaque black. The renderer blends them; consumers of
// pixels (captures) flatten them on demand. Pictures are leased, never copied.
class LayeredFrame final {
public:
    LayeredFrame(std::uint32_t width, std::uint32_t height, std::vector<FrameLayer> layers);

    [[nodiscard]] std::uint32_t Width() const { return width_; }

    [[nodiscard]] std::uint32_t Height() const { return height_; }

    [[nodiscard]] const std::vector<FrameLayer>& Layers() const { return layers_; }

    // Top-left opaque RGBA8, blended on the CPU by the first caller. Safe from any thread.
    [[nodiscard]] const std::vector<std::uint8_t>& Flatten() const;

private:
    std::uint32_t width_, height_;
    std::vector<FrameLayer> layers_;
    mutable std::once_flag flattened_;
    mutable std::vector<std::uint8_t> rgba8_;
};

}  // namespace ogplay::base
