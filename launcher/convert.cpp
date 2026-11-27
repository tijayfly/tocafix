// Video conversion for the launcher: Indeo 4.1 AVI -> MJPEG AVI, using a cut-down static FFmpeg
// (third_party/ffmpeg: indeo4 decoder, mjpeg encoder, avi demuxer/muxer, swscale; LGPL 2.1+).
// The soundtrack (8-bit PCM) is copied as-is. The runtime plays the result itself (WIC JPEG decode + waveOut).
#include "convert.h"

#ifdef TF_HAVE_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <string>

namespace {

std::string Utf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

struct Ctx {
    AVFormatContext* in = nullptr;
    AVFormatContext* out = nullptr;
    AVCodecContext* dec = nullptr;
    AVCodecContext* enc = nullptr;
    SwsContext* sws = nullptr;
    AVFrame* frame = nullptr;
    AVFrame* yuv = nullptr;
    AVPacket* pkt = nullptr;
    ~Ctx() {
        sws_freeContext(sws);
        av_frame_free(&frame);
        av_frame_free(&yuv);
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avcodec_free_context(&enc);
        if (in) avformat_close_input(&in);
        if (out) {
            if (out->pb) avio_closep(&out->pb);
            avformat_free_context(out);
        }
    }
};

bool Drain(Ctx& c, AVStream* vs, AVFrame* f) {
    if (avcodec_send_frame(c.enc, f) < 0) return false;
    AVPacket* p = av_packet_alloc();
    while (avcodec_receive_packet(c.enc, p) == 0) {
        av_packet_rescale_ts(p, c.enc->time_base, vs->time_base);
        p->stream_index = vs->index;
        av_interleaved_write_frame(c.out, p);
    }
    av_packet_free(&p);
    return true;
}

}  // namespace

bool ConvertVideo(const std::wstring& src, const std::wstring& dst, const std::function<void(double)>& progress) {
    av_log_set_level(AV_LOG_ERROR);
    Ctx c;
    std::string in = Utf8(src), out = Utf8(dst);
    if (avformat_open_input(&c.in, in.c_str(), nullptr, nullptr) < 0) return false;
    if (avformat_find_stream_info(c.in, nullptr) < 0) return false;
    int vi = av_find_best_stream(c.in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    int ai = av_find_best_stream(c.in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (vi < 0) return false;
    AVStream* ivs = c.in->streams[vi];

    const AVCodec* dcodec = avcodec_find_decoder(ivs->codecpar->codec_id);
    const AVCodec* ecodec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!dcodec || !ecodec) return false;
    c.dec = avcodec_alloc_context3(dcodec);
    avcodec_parameters_to_context(c.dec, ivs->codecpar);
    if (avcodec_open2(c.dec, dcodec, nullptr) < 0) return false;

    if (avformat_alloc_output_context2(&c.out, nullptr, "avi", out.c_str()) < 0) return false;
    AVStream* vs = avformat_new_stream(c.out, nullptr);
    c.enc = avcodec_alloc_context3(ecodec);
    c.enc->width = c.dec->width;
    c.enc->height = c.dec->height;
    c.enc->pix_fmt = AV_PIX_FMT_YUVJ420P;
    AVRational fr = ivs->avg_frame_rate.num ? ivs->avg_frame_rate : ivs->r_frame_rate;
    if (!fr.num) fr = {15, 1};
    c.enc->time_base = av_inv_q(fr);
    c.enc->flags |= AV_CODEC_FLAG_QSCALE;
    c.enc->global_quality = FF_QP2LAMBDA * 2;
    if (avcodec_open2(c.enc, ecodec, nullptr) < 0) return false;
    avcodec_parameters_from_context(vs->codecpar, c.enc);
    vs->time_base = c.enc->time_base;

    AVStream* as = nullptr;
    if (ai >= 0) {
        as = avformat_new_stream(c.out, nullptr);
        avcodec_parameters_copy(as->codecpar, c.in->streams[ai]->codecpar);
        as->codecpar->codec_tag = 0;
        as->time_base = c.in->streams[ai]->time_base;
    }
    if (avio_open(&c.out->pb, out.c_str(), AVIO_FLAG_WRITE) < 0) return false;
    if (avformat_write_header(c.out, nullptr) < 0) return false;

    c.frame = av_frame_alloc();
    c.yuv = av_frame_alloc();
    c.pkt = av_packet_alloc();
    c.yuv->format = AV_PIX_FMT_YUVJ420P;
    c.yuv->width = c.enc->width;
    c.yuv->height = c.enc->height;
    av_frame_get_buffer(c.yuv, 0);

    int64_t total = ivs->nb_frames > 0 ? ivs->nb_frames : 1, n = 0;
    auto encodeDecoded = [&]() {
        while (avcodec_receive_frame(c.dec, c.frame) == 0) {
            av_frame_make_writable(c.yuv);
            if (c.frame->format == AV_PIX_FMT_YUV410P && c.frame->width == c.yuv->width && c.frame->height == c.yuv->height) {
                // Indeo 4 gives limited-range 4:1:0; MJPEG wants full-range 4:2:0. Done by hand: the cut-down
                // swscale build mangles this conversion's chroma.
                auto full = [](int v, int lo, int span) { int r = ((v - lo) * 255 + span / 2) / span; return uint8_t(r < 0 ? 0 : r > 255 ? 255 : r); };
                auto fullc = [](int v) { int r = 128 + ((v - 128) * 255 + 112) / 224; return uint8_t(r < 0 ? 0 : r > 255 ? 255 : r); };
                int W = c.yuv->width, H = c.yuv->height;
                for (int y = 0; y < H; ++y) {
                    const uint8_t* s0 = c.frame->data[0] + y * c.frame->linesize[0];
                    uint8_t* d0 = c.yuv->data[0] + y * c.yuv->linesize[0];
                    for (int x = 0; x < W; ++x) d0[x] = full(s0[x], 16, 219);
                }
                for (int p = 1; p <= 2; ++p)
                    for (int y = 0; y < (H + 1) / 2; ++y) {
                        const uint8_t* sp = c.frame->data[p] + (y / 2) * c.frame->linesize[p];
                        uint8_t* dp = c.yuv->data[p] + y * c.yuv->linesize[p];
                        for (int x = 0; x < (W + 1) / 2; ++x) dp[x] = fullc(sp[x / 2]);
                    }
            } else {
                c.sws = sws_getCachedContext(c.sws, c.frame->width, c.frame->height, AVPixelFormat(c.frame->format), c.yuv->width,
                                             c.yuv->height, AV_PIX_FMT_YUVJ420P, SWS_BICUBIC, nullptr, nullptr, nullptr);
                sws_scale(c.sws, c.frame->data, c.frame->linesize, 0, c.frame->height, c.yuv->data, c.yuv->linesize);
            }
            c.yuv->pts = n++;
            Drain(c, vs, c.yuv);
            if (progress) progress(double(n) / double(total));
        }
    };
    while (av_read_frame(c.in, c.pkt) >= 0) {
        if (c.pkt->stream_index == vi) {
            if (avcodec_send_packet(c.dec, c.pkt) >= 0) encodeDecoded();
        } else if (as && c.pkt->stream_index == ai) {
            av_packet_rescale_ts(c.pkt, c.in->streams[ai]->time_base, as->time_base);
            c.pkt->stream_index = as->index;
            c.pkt->pos = -1;
            av_interleaved_write_frame(c.out, c.pkt);
        }
        av_packet_unref(c.pkt);
    }
    avcodec_send_packet(c.dec, nullptr);
    encodeDecoded();
    Drain(c, vs, nullptr);
    av_write_trailer(c.out);
    return n > 0;
}

#else
// Built without FFmpeg (e.g. the MSVC build): no conversion.
bool ConvertVideo(const std::wstring&, const std::wstring&, const std::function<void(double)>&) { return false; }
#endif
