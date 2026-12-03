#include "rocc/webrtc/media/media_stream.h"

#include <mutex>
#include <utility>

namespace rocc::webrtc {

class MediaStream::Impl {
public:
    explicit Impl(std::string stream_id) : id_(std::move(stream_id)) {}

    std::string id_;
    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<MediaTrack>> tracks_;
};

MediaStream::MediaStream(std::string stream_id)
    : impl_(std::make_unique<Impl>(std::move(stream_id))) {}

MediaStream::~MediaStream() = default;

std::shared_ptr<MediaStream> MediaStream::Create(std::string stream_id) {
    return std::make_shared<MediaStream>(std::move(stream_id));
}

std::string MediaStream::Id() const {
    return impl_ ? impl_->id_ : std::string{};
}

Error MediaStream::AddTrack(const std::shared_ptr<MediaTrack>& track) {
    if (!track) {
        return Error::Make(ErrorCode::InvalidArgument, "MediaTrack cannot be null");
    }
    const std::string track_id = track->Id();
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    for (const auto& existing : impl_->tracks_) {
        if (existing == track || (!track_id.empty() && existing->Id() == track_id)) {
            return Error::Make(ErrorCode::InvalidArgument,
                               "Track with the same ID already exists in MediaStream");
        }
    }
    impl_->tracks_.push_back(track);
    return Error::Ok();
}

Error MediaStream::RemoveTrack(const std::string& track_id) {
    if (track_id.empty()) {
        return Error::Make(ErrorCode::InvalidArgument, "Track ID cannot be empty");
    }
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    for (auto it = impl_->tracks_.begin(); it != impl_->tracks_.end(); ++it) {
        if ((*it)->Id() == track_id) {
            impl_->tracks_.erase(it);
            return Error::Ok();
        }
    }
    return Error::Make(ErrorCode::InvalidArgument, "Track not found in MediaStream");
}

std::vector<std::shared_ptr<AudioTrack>> MediaStream::GetAudioTracks() const {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    std::vector<std::shared_ptr<AudioTrack>> result;
    for (const auto& t : impl_->tracks_) {
        if (auto audio = std::dynamic_pointer_cast<AudioTrack>(t)) {
            result.push_back(std::move(audio));
        }
    }
    return result;
}

std::vector<std::shared_ptr<VideoTrack>> MediaStream::GetVideoTracks() const {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    std::vector<std::shared_ptr<VideoTrack>> result;
    for (const auto& t : impl_->tracks_) {
        if (auto video = std::dynamic_pointer_cast<VideoTrack>(t)) {
            result.push_back(std::move(video));
        }
    }
    return result;
}

std::vector<std::shared_ptr<MediaTrack>> MediaStream::GetTracks() const {
    std::lock_guard<std::mutex> lock(impl_->mutex_);
    return impl_->tracks_;
}

}  // namespace rocc::webrtc
