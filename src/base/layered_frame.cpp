#include "ogplay/base/layered_frame.h"
#include "ogplay/base/perf_counters.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <utility>

namespace ogplay::base {
namespace {

LayerRect Offset(const LayerRect& rect, const LayerRect& by) {
    return {rect.left + by.left, rect.top + by.top, rect.right + by.left, rect.bottom + by.top};
}

// The picture pixel under the centre of a frame pixel, as a nearest-sampling renderer picks it.
std::size_t Sample(int at, std::uint32_t picture, int frame) {
    return static_cast<std::size_t>((2 * static_cast<std::uint64_t>(at) + 1) * picture /
                                    (2 * static_cast<std::uint64_t>(frame)));
}

void Blend(const FrameLayer& layer, const LayerRect& region, std::uint32_t width, std::vector<std::uint8_t>& out) {
    const auto layer_alpha = static_cast<unsigned>(std::lround(layer.alpha * 255));
    const bool unscaled = layer.width == static_cast<std::uint32_t>(layer.frame.Width());
    for (int y = region.top; y < region.bottom; ++y) {
        const auto* source =
            layer.rgba8->data() + Sample(y - layer.frame.top, layer.height, layer.frame.Height()) * layer.width * 4;
        auto* target = out.data() + (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(region.left)) * 4;
        if (layer.opaque && layer_alpha == 255 && unscaled) {
            const auto count = static_cast<std::size_t>(region.Width());
            std::copy_n(source + static_cast<std::size_t>(region.left - layer.frame.left) * 4, count * 4, target);
            if (!layer.solid)
                for (std::size_t x = 0; x < count; ++x)
                    target[x * 4 + 3] = 255;
            continue;
        }
        for (int x = region.left; x < region.right; ++x, target += 4) {
            const auto* pixel = source + Sample(x - layer.frame.left, layer.width, layer.frame.Width()) * 4;
            const auto alpha = layer.opaque ? layer_alpha : (pixel[3] * layer_alpha + 127) / 255;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                const auto color = pixel[channel] * (layer.premultiplied && !layer.opaque ? layer_alpha : alpha);
                target[channel] =
                    static_cast<std::uint8_t>(std::min(255U, (color + target[channel] * (255 - alpha) + 127) / 255));
            }
        }
    }
}

}  // namespace

LayerRect Intersect(LayerRect a, LayerRect b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
}

std::vector<LayerRect> FrameLayer::Regions(std::uint32_t frame_width, std::uint32_t frame_height) const {
    const auto shown = Intersect(
        Offset(crop, frame), Intersect(frame, {0, 0, static_cast<int>(frame_width), static_cast<int>(frame_height)}));
    std::vector<LayerRect> regions;
    if (!shown.Empty()) regions.push_back(shown);
    for (const auto& relative : holes) {
        const auto hole = Offset(relative, frame);
        std::vector<LayerRect> rest;
        for (const auto& region : regions) {
            const auto cut = Intersect(region, hole);
            if (cut.Empty()) {
                rest.push_back(region);
                continue;
            }
            for (const auto& part : {LayerRect{region.left, region.top, region.right, cut.top},
                                     LayerRect{region.left, cut.top, cut.left, cut.bottom},
                                     LayerRect{cut.right, cut.top, region.right, cut.bottom},
                                     LayerRect{region.left, cut.bottom, region.right, region.bottom}})
                if (!part.Empty()) rest.push_back(part);
        }
        regions = std::move(rest);
    }
    return regions;
}

LayeredFrame::LayeredFrame(std::uint32_t width, std::uint32_t height, std::vector<FrameLayer> layers)
    : width_(width), height_(height), layers_(std::move(layers)) {
    if (width == 0 || height == 0 || width > 4096 || height > 4096)
        throw std::invalid_argument("layered frame dimensions are out of range");
    for (const auto& layer : layers_)
        if (!layer.rgba8 || layer.width == 0 || layer.height == 0 || layer.frame.Empty() ||
            layer.rgba8->size() != static_cast<std::size_t>(layer.width) * layer.height * 4)
            throw std::invalid_argument("frame layer picture does not match its dimensions");
}

const std::vector<std::uint8_t>& LayeredFrame::Flatten() const {
    std::call_once(flattened_, [this] {
        PerfAdd(PerfCounter::present_flattens);
        std::vector<std::uint8_t> out(static_cast<std::size_t>(width_) * height_ * 4);
        for (std::size_t alpha = 3; alpha < out.size(); alpha += 4)
            out[alpha] = 255;
        for (const auto& layer : layers_)
            for (const auto& region : layer.Regions(width_, height_))
                Blend(layer, region, width_, out);
        rgba8_ = std::move(out);
    });
    return rgba8_;
}

}  // namespace ogplay::base
