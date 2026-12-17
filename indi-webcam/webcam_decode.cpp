/*
INDI Webcam CCD Driver: reading and decoding of video frames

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

#include <regex>

namespace webcam_io
{

int readVideoFrame(AVFormatContext *format, AVCodecContext *codec, int videoStream, AVFrame *frame)
{
    AVPacket *packet = av_packet_alloc();
    if (packet == nullptr)
        return AVERROR(ENOMEM);

    int ret;
    for (;;)
    {
        // A frame the decoder still holds from an earlier packet comes first.
        ret = avcodec_receive_frame(codec, frame);
        if (ret != AVERROR(EAGAIN))
            break;

        ret = av_read_frame(format, packet);
        if (ret < 0)
            break;
        // A packet the decoder rejects (damaged on the way) is dropped; the next one may decode.
        if (packet->stream_index == videoStream)
            (void)avcodec_send_packet(codec, packet);
        av_packet_unref(packet);
    }

    av_packet_free(&packet);
    return ret;
}

int dropBufferedPackets(AVFormatContext *format, double staleMicroseconds, unsigned int *reads)
{
    *reads = 0;
    AVPacket *packet = av_packet_alloc();
    if (packet == nullptr)
        return AVERROR(ENOMEM);

    int ret = 0;
    int64_t readTime = -1;
    while (readTime < staleMicroseconds)
    {
        (*reads)++;
        const int64_t then = av_gettime_relative();
        ret = av_read_frame(format, packet);
        readTime = av_gettime_relative() - then;
        // An error ends the loop: at the end of a stream every read fails at once, so the
        // loop would never meet a slow read.
        if (ret < 0)
            break;
        av_packet_unref(packet);
    }

    av_packet_free(&packet);
    return ret == AVERROR(EAGAIN) ? 0 : ret;
}

std::string maskCredentials(const std::string &text)
{
    static const std::regex credentials("://[^/@\\s]*@");
    return std::regex_replace(text, credentials, "://***@");
}

}
