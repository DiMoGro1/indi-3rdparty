/*
INDI Webcam CCD Driver: tests of reading and decoding video frames

Copyright (C) 2026 The INDI Webcam contributors

This driver is free software; you can redistribute it and/or
modify it under the terms of the GNU Lesser General Public
License as published by the Free Software Foundation; either
version 2.1 of the License, or (at your option) any later version.

This library is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
Lesser General Public License for more details.

You should have received a copy of the GNU Lesser General Public
License along with this library; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA

*/

#include "webcam_decode.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <unistd.h>

extern "C" {
#include <libavutil/frame.h>
}

namespace
{

constexpr int WIDTH = 64;
constexpr int HEIGHT = 48;

// Brightness of frame i of the test video, to recognise the frames after decoding.
int lumaOf(int i)
{
    return 16 + 20 * i;
}

/**
 * Writes a short MPEG-2 video to a temporary file and returns its name, or "" on failure.
 *
 * With @p bFrames > 0 the decoder returns no frame for the first packet, as decoders
 * that delay their frames do. With @p audio, every video packet is preceded by a packet
 * of an audio stream, as in RTSP streams of IP cameras with a metadata or audio track.
 */
std::string writeTestVideo(int frames, int bFrames, bool audio)
{
    char path[] = "/tmp/indi-webcam-test-XXXXXX.nut";
    int fd = mkstemps(path, 4);
    if (fd < 0)
        return "";
    close(fd);

    AVFormatContext *out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, "nut", path) < 0)
        return "";
    AVStream *sound = nullptr;
    if (audio)
    {
        // 40 ms of 8 kHz mono PCM per video frame, written as it is, without an encoder.
        sound = avformat_new_stream(out, nullptr);
        sound->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        sound->codecpar->codec_id = AV_CODEC_ID_PCM_S16LE;
        sound->codecpar->sample_rate = 8000;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 24, 100)
        av_channel_layout_default(&sound->codecpar->ch_layout, 1);
#else
        sound->codecpar->channels = 1;
        sound->codecpar->channel_layout = AV_CH_LAYOUT_MONO;
#endif
        sound->time_base = AVRational {1, 25};
    }
    const AVCodec *encoder = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
    AVStream *stream = avformat_new_stream(out, nullptr);
    AVCodecContext *enc = avcodec_alloc_context3(encoder);
    enc->width = WIDTH;
    enc->height = HEIGHT;
    enc->pix_fmt = AV_PIX_FMT_YUV420P;
    enc->time_base = AVRational{1, 25};
    enc->framerate = AVRational{25, 1};
    enc->gop_size = 12;
    enc->max_b_frames = bFrames;
    if (out->oformat->flags & AVFMT_GLOBALHEADER)
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    bool ok = avcodec_open2(enc, encoder, nullptr) >= 0 &&
              avcodec_parameters_from_context(stream->codecpar, enc) >= 0;
    stream->time_base = enc->time_base;
    ok = ok && avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, nullptr) >= 0;

    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    frame->format = enc->pix_fmt;
    frame->width = WIDTH;
    frame->height = HEIGHT;
    ok = ok && av_frame_get_buffer(frame, 0) >= 0;

    AVPacket *soundPacket = av_packet_alloc();
    int64_t soundPts = 0;
    // av_write_frame() keeps the order of the packets as written: the audio packet first.
    auto drain = [&]()
    {
        while (ok && avcodec_receive_packet(enc, packet) == 0)
        {
            if (sound)
            {
                ok = av_new_packet(soundPacket, 640) >= 0;
                if (ok)
                {
                    memset(soundPacket->data, 0, soundPacket->size);
                    soundPacket->stream_index = sound->index;
                    soundPacket->pts = soundPacket->dts = av_rescale_q(soundPts++, AVRational{1, 25}, sound->time_base);
                    ok = av_write_frame(out, soundPacket) >= 0;
                }
                av_packet_unref(soundPacket);
            }
            av_packet_rescale_ts(packet, enc->time_base, stream->time_base);
            packet->stream_index = stream->index;
            ok = ok && av_write_frame(out, packet) >= 0;
            av_packet_unref(packet);
        }
    };

    for (int i = 0; ok && i < frames; i++)
    {
        ok = av_frame_make_writable(frame) >= 0;
        for (int y = 0; ok && y < HEIGHT; y++)
            for (int x = 0; x < WIDTH; x++)
                frame->data[0][y * frame->linesize[0] + x] = static_cast<uint8_t>(lumaOf(i));
        for (int y = 0; ok && y < HEIGHT / 2; y++)
            for (int x = 0; x < WIDTH / 2; x++)
            {
                frame->data[1][y * frame->linesize[1] + x] = 128;
                frame->data[2][y * frame->linesize[2] + x] = 128;
            }
        frame->pts = i;
        ok = ok && avcodec_send_frame(enc, frame) >= 0;
        drain();
    }
    ok = ok && avcodec_send_frame(enc, nullptr) >= 0;
    drain();
    ok = ok && av_write_trailer(out) >= 0;

    av_packet_free(&soundPacket);
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&enc);
    avio_closep(&out->pb);
    avformat_free_context(out);
    if (!ok)
    {
        unlink(path);
        return "";
    }
    return path;
}

// Opens a video file the way the driver opens its input.
struct Input
{
    AVFormatContext *format = nullptr;
    AVCodecContext *codec = nullptr;
    int videoStream = -1;

    explicit Input(const std::string &path)
    {
        if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0 ||
                avformat_find_stream_info(format, nullptr) < 0)
            return;
        videoStream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (videoStream < 0)
            return;
        const AVCodec *decoder = avcodec_find_decoder(format->streams[videoStream]->codecpar->codec_id);
        codec = avcodec_alloc_context3(decoder);
        avcodec_parameters_to_context(codec, format->streams[videoStream]->codecpar);
        if (avcodec_open2(codec, decoder, nullptr) < 0)
            avcodec_free_context(&codec);
    }

    ~Input()
    {
        avcodec_free_context(&codec);
        avformat_close_input(&format);
    }
};

class ReadVideoFrame : public ::testing::Test
{
    protected:
        void open(int bFrames, bool audio)
        {
            if (avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO) == nullptr ||
                    avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO) == nullptr ||
                    av_guess_format("nut", nullptr, nullptr) == nullptr)
                GTEST_SKIP() << "this FFmpeg build has no MPEG-2 codec or no NUT container";
            path = writeTestVideo(FRAMES, bFrames, audio);
            ASSERT_FALSE(path.empty()) << "cannot write the test video";
        }
        void TearDown() override
        {
            if (!path.empty())
                unlink(path.c_str());
        }

        static constexpr int FRAMES = 8;
        std::string path;
};

// An IP camera with a metadata or audio track: a packet of it before every video packet.
TEST_F(ReadVideoFrame, ReturnsAFrameWhenAPacketOfAnotherStreamComesFirst)
{
    ASSERT_NO_FATAL_FAILURE(open(0, true));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.codec, nullptr);
    AVFrame *frame = av_frame_alloc();

    ASSERT_EQ(webcam_io::readVideoFrame(in.format, in.codec, in.videoStream, frame), 0);
    EXPECT_EQ(frame->width, WIDTH);
    EXPECT_EQ(frame->height, HEIGHT);
    EXPECT_NEAR(frame->data[0][0], lumaOf(0), 3);

    av_frame_free(&frame);
}

TEST_F(ReadVideoFrame, ReturnsTheFirstFrameWhenTheDecoderNeedsMorePackets)
{
    ASSERT_NO_FATAL_FAILURE(open(2, false));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.codec, nullptr);
    AVFrame *frame = av_frame_alloc();

    ASSERT_EQ(webcam_io::readVideoFrame(in.format, in.codec, in.videoStream, frame), 0);
    EXPECT_NEAR(frame->data[0][0], lumaOf(0), 3);

    av_frame_free(&frame);
}

TEST_F(ReadVideoFrame, ReturnsEveryFrameInOrderAndThenEndOfFile)
{
    ASSERT_NO_FATAL_FAILURE(open(2, true));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.codec, nullptr);
    AVFrame *frame = av_frame_alloc();

    int i = 0;
    int ret;
    while ((ret = webcam_io::readVideoFrame(in.format, in.codec, in.videoStream, frame)) == 0)
    {
        EXPECT_NEAR(frame->data[0][0], lumaOf(i), 3) << "frame " << i;
        av_frame_unref(frame);
        i++;
    }
    // The decoder still holds the last frames when the file ends; they are not returned
    // here because the driver reads endless streams and never drains the decoder.
    EXPECT_LE(i, FRAMES);
    EXPECT_GE(i, FRAMES - 3);
    EXPECT_EQ(ret, AVERROR_EOF);

    av_frame_free(&frame);
}

TEST_F(ReadVideoFrame, SkipsPacketsOfOtherStreams)
{
    ASSERT_NO_FATAL_FAILURE(open(0, false));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.codec, nullptr);
    AVFrame *frame = av_frame_alloc();

    // With a stream index that matches no packet, nothing is decoded until the file ends.
    EXPECT_EQ(webcam_io::readVideoFrame(in.format, in.codec, in.videoStream + 1, frame), AVERROR_EOF);

    av_frame_free(&frame);
}

using DropBufferedPackets = ReadVideoFrame;

// A source that has gone away: every read fails at once with "End of file", so no read
// is ever slow. The loop must end at the error instead of reading forever.
TEST_F(DropBufferedPackets, StopsAtTheEndOfTheStream)
{
    ASSERT_NO_FATAL_FAILURE(open(0, true));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.format, nullptr);

    unsigned int reads = 0;
    EXPECT_EQ(webcam_io::dropBufferedPackets(in.format, 1e12, &reads), AVERROR_EOF);
    // Every video and audio packet, and the read that met the end.
    EXPECT_GE(reads, static_cast<unsigned int>(FRAMES + 1));
    EXPECT_LE(reads, static_cast<unsigned int>(2 * FRAMES + 1));

    // A second call at the end returns at once too.
    EXPECT_EQ(webcam_io::dropBufferedPackets(in.format, 1e12, &reads), AVERROR_EOF);
    EXPECT_EQ(reads, 1u);
}

// A slow packet is a current one: reading stops there, and only the packets read are dropped.
TEST_F(DropBufferedPackets, StopsAtTheFirstSlowRead)
{
    ASSERT_NO_FATAL_FAILURE(open(0, false));
    if (IsSkipped())
        return;
    Input in(path);
    ASSERT_NE(in.format, nullptr);

    unsigned int reads = 0;
    // With a limit of 0 every read counts as slow, so the first one ends the loop.
    EXPECT_EQ(webcam_io::dropBufferedPackets(in.format, 0, &reads), 0);
    EXPECT_EQ(reads, 1u);

    // One packet per frame (no B-frames, no audio): all but the first are still there.
    AVPacket *packet = av_packet_alloc();
    int left = 0;
    while (av_read_frame(in.format, packet) == 0)
    {
        left++;
        av_packet_unref(packet);
    }
    EXPECT_EQ(left, FRAMES - 1);
    av_packet_free(&packet);
}

TEST(MaskCredentials, HidesUserAndPassword)
{
    EXPECT_EQ(webcam_io::maskCredentials("rtsp://admin:secret@192.168.1.10:554/stream=0"),
              "rtsp://***@192.168.1.10:554/stream=0");
    EXPECT_EQ(webcam_io::maskCredentials("http://iphone:password@10.0.0.2:8080"), "http://***@10.0.0.2:8080");
    EXPECT_EQ(webcam_io::maskCredentials("Trying rtsp://u:p@a/x and http://v:q@b/y"),
              "Trying rtsp://***@a/x and http://***@b/y");
}

TEST(MaskCredentials, LeavesAddressesWithoutCredentialsAlone)
{
    EXPECT_EQ(webcam_io::maskCredentials("rtsp://192.168.1.10:554/stream=0"), "rtsp://192.168.1.10:554/stream=0");
    EXPECT_EQ(webcam_io::maskCredentials("/dev/video0"), "/dev/video0");
    EXPECT_EQ(webcam_io::maskCredentials("mail me at someone@example.com"), "mail me at someone@example.com");
}

}

int main(int argc, char **argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
