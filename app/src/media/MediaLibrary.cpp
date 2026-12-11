#include "MediaLibrary.h"
#include "editor/project/Project.h"
#include <algorithm>
#include <unordered_set>

namespace catchim::media {

namespace {
std::string mediaTypeToString(MediaType type) {
    switch (type) {
        case MediaType::Video: return "video";
        case MediaType::Audio: return "audio";
        case MediaType::Image: return "image";
    }
    return {};
}

bool mediaTypeFromString(const std::string& value, MediaType& type) {
    if (value == "video") type = MediaType::Video;
    else if (value == "audio") type = MediaType::Audio;
    else if (value == "image") type = MediaType::Image;
    else return false;
    return true;
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

std::filesystem::path pathFromUtf8(const std::string& path) {
    std::u8string encoded;
    encoded.reserve(path.size());
    for (const unsigned char byte : path) encoded.push_back(static_cast<char8_t>(byte));
    return std::filesystem::path(encoded);
}
} // namespace

void saveMediaReferences(editor::Project& project, const MediaLibrary& library) {
    auto& references = project.mediaAssets();
    references.clear();
    references.reserve(library.assets().size());
    for (const auto& asset : library.assets()) {
        if (!asset) continue;
        const auto fps = asset->fps();
        references.push_back({
            asset->id().str(),
            pathToUtf8(asset->filePath()),
            asset->displayName(),
            mediaTypeToString(asset->type()),
            asset->fileSize(),
            asset->duration().ticks(),
            asset->width(),
            asset->height(),
            fps.numerator,
            fps.denominator,
            asset->hasAudio(),
            asset->hasVideo(),
            asset->sampleRate(),
            asset->channels(),
            asset->codec()
        });
    }
}

void restoreMediaReferences(const editor::Project& project, MediaLibrary& library) {
    std::unordered_set<std::string> referencedIds;
    for (const auto& scene : project.scenes()) {
        for (const auto* track : scene.timeline().allTracks()) {
            if (!track) continue;
            for (const auto& clip : track->clips()) {
                if (!clip.mediaId().isEmpty()) referencedIds.insert(clip.mediaId().str());
            }
        }
    }

    std::unordered_set<std::string> restoredIds;
    std::vector<std::shared_ptr<MediaAsset>> restored;
    restored.reserve(project.mediaAssets().size() + library.assets().size());
    for (const auto& reference : project.mediaAssets()) {
        MediaType type;
        if (reference.id.empty() || reference.path.empty() ||
            !mediaTypeFromString(reference.type, type) ||
            !restoredIds.insert(reference.id).second) {
            continue;
        }

        auto asset = std::make_shared<MediaAsset>(
            core::MediaId(reference.id), pathFromUtf8(reference.path), type);
        asset->setDisplayName(reference.displayName);
        asset->setFileSize(reference.fileSize);
        asset->setDuration(core::TimelineTime(reference.durationTicks));
        asset->setDimensions(reference.width, reference.height);
        asset->setFps(core::FrameRate{reference.fpsNumerator, reference.fpsDenominator});
        asset->setHasAudio(reference.hasAudio);
        asset->setHasVideo(reference.hasVideo);
        asset->setSampleRate(reference.sampleRate);
        asset->setChannels(reference.channels);
        asset->setCodec(reference.codec);
        restored.push_back(std::move(asset));
    }

    // Legacy project files did not include a media manifest. Reuse matching
    // in-memory assets when opening one during the same app session.
    for (const auto& asset : library.assets()) {
        if (!asset || !referencedIds.contains(asset->id().str()) ||
            !restoredIds.insert(asset->id().str()).second) {
            continue;
        }
        restored.push_back(asset);
    }
    library.assets() = std::move(restored);
}

void MediaLibrary::addAsset(std::shared_ptr<MediaAsset> asset) {
    if (!asset) return;
    auto it = std::find_if(assets_.begin(), assets_.end(), [&](const auto& a) {
        return a->id() == asset->id();
    });
    if (it == assets_.end()) {
        assets_.push_back(std::move(asset));
    }
}

bool MediaLibrary::removeAsset(const core::MediaId& id) {
    auto it = std::find_if(assets_.begin(), assets_.end(), [&](const auto& a) {
        return a->id() == id;
    });
    if (it != assets_.end()) {
        assets_.erase(it);
        return true;
    }
    return false;
}

std::shared_ptr<MediaAsset> MediaLibrary::findAsset(const core::MediaId& id) const {
    for (const auto& a : assets_) {
        if (a->id() == id) return a;
    }
    return nullptr;
}

std::shared_ptr<MediaAsset> MediaLibrary::findAssetByPath(const std::filesystem::path& path) const {
    for (const auto& a : assets_) {
        if (std::filesystem::equivalent(a->filePath(), path)) return a;
    }
    return nullptr;
}

void MediaLibrary::clear() {
    assets_.clear();
}

} // namespace catchim::media
