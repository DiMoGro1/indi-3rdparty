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

#pragma once

#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/time.h>
}

namespace webcam_io
{

/**
 * Reads packets from @p format and feeds those of stream @p videoStream to the
 * decoder @p codec until it returns one frame in @p frame.
 *
 * One packet is not always a frame: packets of other streams (the audio of an IP
 * camera) are skipped, and a decoder can need more than one packet before it returns
 * its first frame (B-frames, frame threads). A packet the decoder rejects is dropped.
 *
 * @return 0 when @p frame holds a frame, otherwise the negative AVERROR code of
 * av_read_frame() or avcodec_receive_frame(). AVERROR(EAGAIN) means the input had
 * no packet ready yet.
 */
int readVideoFrame(AVFormatContext *format, AVCodecContext *codec, int videoStream, AVFrame *frame);

/**
 * Reads and drops the packets @p format holds already, so that the next read returns
 * a current one. Reading stops at the first packet that takes @p staleMicroseconds or
 * longer to arrive (a new packet, not one from the buffer), when the input has no
 * packet ready, and at the first error, such as the end of a stream whose source has
 * gone away.
 *
 * @param reads is set to the number of reads, the one that ended the loop included.
 * @return 0, or the negative AVERROR code of the read that failed. AVERROR(EAGAIN)
 * (no packet ready) is not an error here and returns 0.
 */
int dropBufferedPackets(AVFormatContext *format, double staleMicroseconds, unsigned int *reads);

/**
 * Returns @p text with the user name and password of every URL in it replaced by
 * three asterisks, so stream addresses can be logged: "user:secret@" in
 * "rtsp://user:secret@host/stream" becomes "***@".
 */
std::string maskCredentials(const std::string &text);

}
