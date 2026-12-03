#pragma once

/**
 * @file media_stream.h
 * @brief Logical grouping of AudioTracks and VideoTracks under a stream ID.
 */

#include "rocc/webrtc/media/audio_track.h"
#include "rocc/webrtc/media/video_track.h"
#include "rocc/webrtc/webrtc_error.h"
#include "rocc/webrtc/webrtc_export.h"

#include <memory>
#include <string>
#include <vector>

namespace rocc::webrtc {

/**
 * @brief Thread-safe logical container associating tracks with a MediaStream ID.
 */
class ROCC_WEBRTC_API MediaStream {
public:
    class Impl;

    explicit MediaStream(std::string stream_id);
    ~MediaStream();

    MediaStream(const MediaStream&) = delete;
    MediaStream& operator=(const MediaStream&) = delete;
    MediaStream(MediaStream&&) = delete;
    MediaStream& operator=(MediaStream&&) = delete;

    [[nodiscard]] static std::shared_ptr<MediaStream> Create(std::string stream_id);

    [[nodiscard]] std::string Id() const;
    [[nodiscard]] Error AddTrack(const std::shared_ptr<MediaTrack>& track);
    [[nodiscard]] Error RemoveTrack(const std::string& track_id);

    [[nodiscard]] std::vector<std::shared_ptr<AudioTrack>> GetAudioTracks() const;
    [[nodiscard]] std::vector<std::shared_ptr<VideoTrack>> GetVideoTracks() const;
    [[nodiscard]] std::vector<std::shared_ptr<MediaTrack>> GetTracks() const;

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

}  // namespace rocc::webrtc
