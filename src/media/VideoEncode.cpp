#include "media/VideoEncode.h"

#include "core/Paths.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cctype>
#include <cmath>
#include <vector>

namespace lila::media
{
namespace
{
std::string encodeError(const std::string& what, int code)
{
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(code, text, sizeof text);
    return what + " failed: " + text;
}

class FfmpegWriter final : public video::Writer
{
public:
    ~FfmpegWriter() override
    {
        finish(nullptr);
        av_frame_free(&mFrame);
        av_packet_free(&mPacket);
        sws_freeContext(mScale);
        avcodec_free_context(&mEncoder);
        if (mFile && mFile->pb)
            avio_closep(&mFile->pb);
        avformat_free_context(mFile);
    }

    bool init(const std::filesystem::path& path, const video::Options& o, std::string* err)
    {
        const std::string file = paths::toUtf8(path);
        const bool prores = o.codec == "prores";
        const bool hevc = o.codec == "hevc" || o.codec == "h265";
        mAlpha = prores && o.alpha;
        mUnmultiply = mAlpha && !o.premultiplied;
        mWidth = std::max(o.width & ~1, 2);
        mHeight = std::max(o.height & ~1, 2);
        mSourceWidth = o.width;

        if (int r = avformat_alloc_output_context2(&mFile, nullptr, nullptr, file.c_str()); r < 0)
            return fail(err, encodeError("creating " + file, r));
        const AVCodec* codec = avcodec_find_encoder_by_name(prores ? "prores_ks" : hevc ? "hevc_mf" : "h264_mf");
        if (!codec)
            return fail(err, "this build has no " + o.codec + " encoder for " + file);
        mEncoder = avcodec_alloc_context3(codec);
        mEncoder->width = mWidth;
        mEncoder->height = mHeight;
        const double fps = std::clamp(o.fps, 1.0, 240.0);
        mEncoder->framerate = av_d2q(fps, 100000);
        mEncoder->time_base = av_inv_q(mEncoder->framerate);
        mEncoder->sample_aspect_ratio = {1, 1};
        mEncoder->color_range = AVCOL_RANGE_MPEG;
        mEncoder->colorspace = AVCOL_SPC_BT709;
        mEncoder->color_primaries = AVCOL_PRI_BT709;
        mEncoder->color_trc = AVCOL_TRC_BT709;
        AVDictionary* options = nullptr;
        if (prores)
        {
            mEncoder->pix_fmt = mAlpha ? AV_PIX_FMT_YUVA444P10LE : AV_PIX_FMT_YUV444P10LE;
            mEncoder->thread_count = 0;
            av_dict_set(&options, "profile", "4444", 0);
            av_dict_set(&options, "vendor", "apl0", 0);
            av_dict_set(&options, "alpha_bits", mAlpha ? "16" : "0", 0);
        }
        else
        {
            mEncoder->pix_fmt = AV_PIX_FMT_NV12;
            if (!hevc)
                mEncoder->profile = AV_PROFILE_H264_HIGH;
            // Bits per pixel per frame, from a soft web encode up to near lossless, as the .mp4 writer picks them.
            const double bpp = 0.05 + 0.35 * std::clamp(o.quality, 0.0, 1.0) * (hevc ? 0.7 : 1.0);
            mEncoder->bit_rate = o.bitrate > 0 ? o.bitrate : std::clamp<int64_t>(int64_t(double(mWidth) * mHeight * fps * bpp), 100000, 400000000);
            mEncoder->gop_size = std::max(1, int(std::lround(fps)));
        }
        if (mFile->oformat->flags & AVFMT_GLOBALHEADER)
            mEncoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        int r = avcodec_open2(mEncoder, codec, &options);
        av_dict_free(&options);
        if (r < 0)
            return fail(err, encodeError(hevc ? "the HEVC encoder (install HEVC Video Extensions)" : "the " + std::string(codec->name) + " encoder", r));

        mStream = avformat_new_stream(mFile, nullptr);
        avcodec_parameters_from_context(mStream->codecpar, mEncoder);
        mStream->time_base = mEncoder->time_base;
        mStream->avg_frame_rate = mEncoder->framerate;
        if (r = avio_open(&mFile->pb, file.c_str(), AVIO_FLAG_WRITE); r < 0)
            return fail(err, encodeError("creating " + file, r));
        // Matroska holds a cluster back until it is complete, so short ones keep the file on disk up to date.
        av_dict_set(&options, "cluster_time_limit", "1000", 0);
        mFile->flags |= AVFMT_FLAG_FLUSH_PACKETS;
        r = avformat_write_header(mFile, &options);
        av_dict_free(&options);
        if (r < 0)
            return fail(err, encodeError("writing " + file, r));
        mHeader = true;

        mPacket = av_packet_alloc();
        mFrame = av_frame_alloc();
        mFrame->format = mEncoder->pix_fmt;
        mFrame->width = mWidth;
        mFrame->height = mHeight;
        mFrame->color_range = mEncoder->color_range;
        mFrame->colorspace = mEncoder->colorspace;
        mFrame->color_primaries = mEncoder->color_primaries;
        mFrame->color_trc = mEncoder->color_trc;
        if (r = av_frame_get_buffer(mFrame, 0); r < 0)
            return fail(err, encodeError("allocating a frame", r));
        mScale = sws_getContext(mWidth, mHeight, mAlpha ? AV_PIX_FMT_BGRA : AV_PIX_FMT_BGR0, mWidth, mHeight, mEncoder->pix_fmt,
                                SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INP, nullptr, nullptr, nullptr);
        if (!mScale)
            return fail(err, "converting frames for the encoder failed");
        const int* bt709 = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(mScale, bt709, 1, bt709, 0, 0, 1 << 16, 1 << 16);
        return true;
    }

    bool add(const uint8_t* bgra, std::string* err) override
    {
        if (!mHeader || mDone)
            return fail(err, "the video is closed");
        if (mUnmultiply)
        {
            mStraight.assign(bgra, bgra + size_t(mSourceWidth) * size_t(mHeight) * 4);
            for (size_t i = 0; i < mStraight.size(); i += 4)
                if (const int a = mStraight[i + 3]; a > 0 && a < 255)
                    for (size_t c = 0; c < 3; ++c)
                        mStraight[i + c] = uint8_t(std::min(255, (mStraight[i + c] * 255 + a / 2) / a));
            bgra = mStraight.data();
        }
        if (int r = av_frame_make_writable(mFrame); r < 0)
            return fail(err, encodeError("encoding a frame", r));
        const uint8_t* from[4] = {bgra, nullptr, nullptr, nullptr};
        const int stride[4] = {mSourceWidth * 4, 0, 0, 0};
        sws_scale(mScale, from, stride, 0, mHeight, mFrame->data, mFrame->linesize);
        mFrame->pts = mFrames++;
        return encode(mFrame, err);
    }

    bool finish(std::string* err) override
    {
        if (!mHeader || mDone)
            return true;
        mDone = true;
        const bool flushed = encode(nullptr, err);
        const int r = av_write_trailer(mFile);
        avio_closep(&mFile->pb);
        return r < 0 ? fail(err, encodeError("finishing the file", r)) : flushed;
    }

    void abandon() override { finish(nullptr); }

private:
    /** Hands the encoder a frame, or null to flush it, and writes the packets it has ready. */
    bool encode(const AVFrame* frame, std::string* err)
    {
        int r = avcodec_send_frame(mEncoder, frame);
        while (r >= 0)
        {
            r = avcodec_receive_packet(mEncoder, mPacket);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF)
                return true;
            if (r < 0)
                break;
            if (mPacket->duration <= 0)
                mPacket->duration = 1;
            av_packet_rescale_ts(mPacket, mEncoder->time_base, mStream->time_base);
            mPacket->stream_index = mStream->index;
            r = av_interleaved_write_frame(mFile, mPacket);
        }
        return r >= 0 || fail(err, encodeError("encoding a frame", r));
    }

    static bool fail(std::string* err, std::string e)
    {
        if (err)
            *err = std::move(e);
        return false;
    }

    AVFormatContext* mFile = nullptr;
    AVCodecContext* mEncoder = nullptr;
    AVStream* mStream = nullptr;
    AVFrame* mFrame = nullptr;
    AVPacket* mPacket = nullptr;
    SwsContext* mScale = nullptr;
    std::vector<uint8_t> mStraight;
    int mWidth = 0, mHeight = 0, mSourceWidth = 0;
    int64_t mFrames = 0;
    bool mAlpha = false, mUnmultiply = false, mHeader = false, mDone = false;
};
} // namespace

std::unique_ptr<video::Writer> openVideoWriter(const std::filesystem::path& path, const video::Options& options, std::string* err)
{
    std::string ext = paths::toUtf8(path.extension());
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (ext != ".mkv" && ext != ".mov")
        return video::Writer::open(path, options, err);
    auto w = std::make_unique<FfmpegWriter>();
    if (!w->init(path, options, err))
        return nullptr;
    return w;
}
} // namespace lila::media
