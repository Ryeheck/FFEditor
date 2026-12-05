#include "Decoder.h"
#include "FrameQueue.hpp"
#include "../EventBus.h"

#include <QString>
#include <QDebug>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iso646.h>
#include <mutex>
#include <qdebug.h>
#include <qhashfunctions.h>
#include <qlogging.h>
#include <qminmax.h>
#include <qmutex.h>
#include <qtypes.h>
#include <thread>

extern "C" {
#include <libavutil/mathematics.h>
#include <libavcodec/codec.h>
#include <libavcodec/codec_id.h>
#include <libavutil/rational.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libavutil/frame.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
#include <libavcodec/packet.h>
#include <libavutil/error.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

static int64_t pktDtsExtract(const AVPacket *pkt) {
    if (!pkt)  return 0;
    return pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts;
}

static int64_t pktSizeExtract(const AVPacket *pkt) {
    if (!pkt)  return 0;
    return pkt->size;
}

static int64_t VFrameMsExtract(const videoFrame &VFrame) {
    return VFrame.posMs;
}

static int64_t VFrameSizeExtract(const videoFrame &VFrame) {
    const AVFrame *frame = VFrame.frame.get();
    if (!frame)  return 0;
    return av_image_get_buffer_size((AVPixelFormat)frame->format,
                                    frame->width, frame->height, 1);
}

static int64_t AFrameMsExtract(const audioFrame &aFrame) {
    return aFrame.posMs;
}

static int64_t AFrameSizeExtract(const audioFrame &aFrame) {
    return static_cast<int64_t>(aFrame.samples.size() * sizeof(float));
}

bool Decoder::isPaused() {
    return !m_paused.load() || m_abort.load();
}

Decoder::Decoder(QObject *parent) : QObject(parent)
{
    connect(&EventBus::instance(), &EventBus::seekRequested, this, &Decoder::seek);
}

bool Decoder::loadSource(const QString &filename)
{
    // Close old video file and reset 
    clear();
    reset();

    // Open new video file  
    if (avformat_open_input(&m_formatContext, filename.toUtf8().constData(), NULL, NULL) != 0) {
        qDebug() << "Couldn't open video file: " << filename;
        clear();
        return false;
    }

    // find stream info
    if (avformat_find_stream_info(m_formatContext, NULL) != 0) {
        qDebug() << "Couldn't find stream info";
        clear();
        return false;
    }

    // Current streams
    m_videoStreamIndex = -1;
    m_audioStreamIndex = -1;
    for (int i = 0; i < m_formatContext->nb_streams; ++i)
    {
        if(m_formatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) 
            m_videoStreamIndex = i;
        if (m_formatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) 
            m_audioStreamIndex = i;
            
        if (m_videoStreamIndex != -1 && m_audioStreamIndex != -1)
            break;
    }
    
    // Not any streams
    if (m_videoStreamIndex == -1 || m_audioStreamIndex == -1) {
        qDebug() << "Couldn't open stream\n" 
                 << "Video stream:" << m_videoStreamIndex
                 << "Audio stream:" << m_audioStreamIndex;
        clear();
        return false;
    }

    // Init queues
    m_pktVQueue.init(pktDtsExtract, 
                     m_formatContext->streams[m_videoStreamIndex]->time_base, 
                     pktSizeExtract
    );
    m_pktAQueue.init(pktDtsExtract, 
                     m_formatContext->streams[m_audioStreamIndex]->time_base, 
                     pktSizeExtract
    );
    m_frameVQueue.init(VFrameMsExtract, 
                       AVRational{1, 1000}, 
                       VFrameSizeExtract
    );
    m_frameAQueue.init(AFrameMsExtract, 
                       AVRational{1, 1000}, 
                       AFrameSizeExtract
    );

    // Open codecs
    AVCodecParameters *codecParams = m_formatContext->streams[m_videoStreamIndex]->codecpar;

    const AVCodec *codec = nullptr;
    if (codecParams->codec_id == AV_CODEC_ID_AV1)
        for (const char *name : {"libdav1d", "libaom-av1", "av1"}) { // AV decoders
            codec = avcodec_find_decoder_by_name(name);
            if (codec)  break;
        }
    else
        codec = avcodec_find_decoder(codecParams->codec_id);

    // Video codec
    m_codecContextVideo = avcodec_alloc_context3(codec);
    if (!m_codecContextVideo) {
        qDebug() << "Couldn't allocate codec context";
        clear();
        return false;
    }
    if (avcodec_parameters_to_context(m_codecContextVideo, codecParams) != 0) {
        qDebug() << "Couldn't copy codec params to codec context";
        clear();
        return false;
    }
    if (avcodec_open2(m_codecContextVideo, codec, NULL) != 0) {
        qDebug() << "Couldn't open codec";
        clear();
        return false;
    }

    // Open codecs
    codecParams = m_formatContext->streams[m_audioStreamIndex]->codecpar;
    
    codec = nullptr;
    if (codecParams->codec_id == AV_CODEC_ID_AV1)
        for (const char *name : {"libdav1d", "libaom-av1", "av1"}) { // AV decoders
            codec = avcodec_find_decoder_by_name(name);
            if (codec)  break;
        }
    else
        codec = avcodec_find_decoder(codecParams->codec_id);

    // Audio codec
    m_codecContextAudio = avcodec_alloc_context3(codec);
    if (!m_codecContextAudio) {
        qDebug() << "Couldn't allocate codec context";
        clear();
        return false;
    }
    if (avcodec_parameters_to_context(m_codecContextAudio, codecParams) != 0) {
        qDebug() << "Couldn't copy codec params to codec context";
        clear();
        return false;
    }
    if (avcodec_open2(m_codecContextAudio, codec, NULL) != 0) {
        qDebug() << "Couldn't open codec";
        clear();
        return false;
    }

    initAudio();
    notify();
    return true;
}

void Decoder::notify()
{
    // Send duration in UI
    qint64 durationMs = getDuration();
    m_duration        = durationMs;

    emit EventBus::instance().durationChanged(durationMs);

    m_abort.store(false);
}

bool Decoder::initAudio(int channels)
{
    if (!m_codecContextAudio) {
        qDebug() << "contextAudio not init";
        return false;
    }
    if (m_swrContext)
        swr_free(&m_swrContext);

    
    AVChannelLayout chLayout;
    m_channels = channels;

    if (m_channels == 1) {
        chLayout = AV_CHANNEL_LAYOUT_MONO;
        m_sampleRate = 44100;
    } else if (m_channels == 2) {
        chLayout = AV_CHANNEL_LAYOUT_STEREO;
        m_sampleRate = 48000;
    } else {
        qDebug() << "Audio can't play in " << m_channels << "channels";
        return false;
    }

    int ret = swr_alloc_set_opts2(&m_swrContext, 
                                  &chLayout, 
                                  AV_SAMPLE_FMT_FLT, 
                                  m_sampleRate, 
                                  &m_codecContextAudio->ch_layout,
                                  m_codecContextAudio->sample_fmt,
                                  m_codecContextAudio->sample_rate, 
                                  0, nullptr);
    
    if (ret < 0 || !m_swrContext) {
        qDebug() << "Failed to allocate swrContext: " << errorString(ret);
        return false;
    }
    if (swr_init(m_swrContext) < 0) {
        qDebug() << "Couldn't init swrContext";
        return false;
    }
    return true;
}

void Decoder::demuxLoop()
{
    while (!m_abort.load())
    {
        waitIfPause();
        if (m_seekReq.exchange(false)) {
            seekTo(m_seekTargetMs.load());
            continue;
        }

        if (demuxShouldWait()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        AVPacket *packet = av_packet_alloc();

        int ret = av_read_frame(m_formatContext, packet);
        if (ret < 0) { // If any error
            av_packet_free(&packet);

            m_pktAQueue.push(nullptr);
            m_pktVQueue.push(nullptr);
            
            qDebug() << "Demux: " << errorString(ret);
            break;
        }

        if (packet->stream_index == m_videoStreamIndex) {         // Video packet
            if (!m_pktVQueue.push(std::move(packet))) {
                av_packet_free(&packet);
                break;
            }
        } else if (packet->stream_index == m_audioStreamIndex) {  // Audio packet
            if (!m_pktAQueue.push(std::move(packet))) {
                av_packet_free(&packet);
                break;
            }
        } else {                                                  // Another
            av_packet_free(&packet);
        }
    }
}

bool Decoder::drainVideoFrame(AVFrame *frame)
{
    if (!m_codecContextVideo || m_videoStreamIndex) {
        qDebug() << "Not init context of video or not a index of video";
        return false;
    }

    while (!m_abort.load()) // FRAME LOAD
    {
        int ret = avcodec_receive_frame(m_codecContextVideo, frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return true;
        if (ret < 0) {
            qDebug() << "Drain video send: " << errorString(ret);
            return false;
        }

        qint64 posMs = getFramePosMs(frame, m_videoStreamIndex);
        if (isSeeking()) {
            if (m_preview.exchange(false)) {
                videoFrame vFrame;
                vFrame.posMs   = posMs;
                vFrame.frame   = cloneToSharedPtr(frame);
                vFrame.preview = true;

                m_frameVQueue.push(std::move(vFrame));
            }
            if (posMs < m_seekTargetMs.load()) {
                av_frame_unref(frame);
                continue;
            }
            m_isSeekV.store(false);
        }

        videoFrame vFrame;
        vFrame.posMs = posMs;
        vFrame.frame = cloneToSharedPtr(frame);

        // Push frame to queue
        if (!m_frameVQueue.push(std::move(vFrame))) {
            // If queue is full
            av_frame_unref(frame);
            return false;
        }
        av_frame_unref(frame);
    }
    return false;
}

void Decoder::decodeVideoLoop()
{
    AVFrame *frame = av_frame_alloc();

    constexpr int64_t durMs  = 1000;                // Max queue = 1 sec
    constexpr int64_t KBytes = 200 * 1024 * 1024;  // Max queue = 200 MB
    AVPacket *packet;

    while (!m_abort.load()) 
    {
        waitIfPause();
        if (m_frameVQueue.isFull(durMs, KBytes)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        packet = nullptr;
        if (!m_pktVQueue.pop(packet)) 
            break;

        // End file
        if (packet == nullptr) {
            std::lock_guard<std::mutex> lock(m_videoMtx);

            avcodec_send_packet(m_codecContextVideo, nullptr);
            drainVideoFrame(frame);
            m_frameVQueue.push(videoFrame{});
            break;
        }

        {
            std::lock_guard<std::mutex> lock(m_videoMtx);

            int ret = avcodec_send_packet(m_codecContextVideo, packet);
            av_packet_free(&packet);
            if (ret < 0) continue;
            if (!drainVideoFrame(frame)) {
                qDebug() << "drain video frame send false";
                // Something..
            }
        }
    }
    av_frame_free(&frame);
}

bool Decoder::drainAudioFrame(AVFrame *frame)
{
    if (!m_swrContext)  return false;

    while (!m_abort.load())
    {  
        int ret = avcodec_receive_frame(m_codecContextAudio, frame);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            return true;
        if (ret < 0) {
            qDebug() << "Drain audio send: " << errorString(ret);
            return false;
        }

        qint64 posMs = getFramePosMs(frame, m_audioStreamIndex);
        if (isSeeking()) {
            if (posMs < m_seekTargetMs.load()) {
                av_frame_unref(frame);
                continue;
            }
            m_isSeekA.store(false);
        }

        if (m_Iframe.exchange(false)) 
            emit EventBus::instance().positionAudioChanged(posMs);

        audioFrame aFrame;
        aFrame.posMs = posMs;

        //  maxOutSamples = (delay + in_rate) * m_sampleRate / in_rate
        int maxOutSamples = av_rescale_rnd(
                                swr_get_delay(m_swrContext, m_codecContextAudio->sample_rate) 
                                    + frame->nb_samples, 
                                m_sampleRate, m_codecContextAudio->sample_rate, AV_ROUND_UP
        );

        // Alloc for audio
        aFrame.samples.resize(maxOutSamples * m_channels);
        uint8_t *outData = reinterpret_cast<uint8_t *>(aFrame.samples.data());

        int samples = swr_convert(m_swrContext, &outData, maxOutSamples, 
                                (const uint8_t **)frame->data, frame->nb_samples);
                    
        // Actuall samples for audio
        aFrame.samples.resize(samples * m_channels);

        // Push frame to queue
        if (!m_frameAQueue.push(std::move(aFrame))) {
            // If queue is full
            av_frame_unref(frame);
            return false;
        }
        av_frame_unref(frame);
    }
    return false;
}

void Decoder::decodeAudioLoop()
{
    if (!m_swrContext) {
        qDebug() << "Decoder not init audio";
        return;
    }
    AVFrame *frame = av_frame_alloc();

    int64_t durMs  = 5000;             // Max queue = 5 sec
    int64_t KBytes = 5 * 1024 * 1024;  // Max queue = 5 Mb
    AVPacket *packet;

    while (!m_abort.load()) 
    {
        waitIfPause();
        if (m_frameAQueue.isFull(durMs, KBytes)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        packet = nullptr;
        if (!m_pktAQueue.pop(packet)) 
            break;

        {
            std::lock_guard<std::mutex> lock(m_audioMtx);

            // End file
            if (packet == nullptr) {
                m_frameAQueue.push(audioFrame{});
                break;
            }

            int ret = avcodec_send_packet(m_codecContextAudio, packet);
            av_packet_free(&packet);

            if (ret < 0) continue;
            if (!drainAudioFrame(frame)) {
                qDebug() << "drain audio frame send false";
                // Something..
            }
        }
    }
    av_frame_free(&frame);
}

void Decoder::waitIfPause()
{
    std::unique_lock locker(m_pauseMtx);
    m_pauseCv.wait(locker, [&] () {  return !m_paused.load() || m_abort.load();  });
}

void Decoder::pause()
{
    std::lock_guard locker(m_pauseMtx);
    m_paused.store(true);
}

void Decoder::resume()
{
    {
        std::lock_guard locker(m_pauseMtx);
        m_paused.store(false);
    }
    m_pauseCv.notify_all();
}

void Decoder::stop()
{
    m_abort.store(true);

    m_pktAQueue  .abort();
    m_pktVQueue  .abort();
    m_frameAQueue.abort();
    m_frameVQueue.abort();
}

void Decoder::clear()
{
    stop();
    m_pktAQueue  .clear();
    m_pktVQueue  .clear();
    m_frameAQueue.clear();
    m_frameVQueue.clear();

    if (m_codecContextVideo)  avcodec_free_context(&m_codecContextVideo);
    if (m_codecContextAudio)  avcodec_free_context(&m_codecContextAudio);
    if (m_formatContext)      avformat_close_input(&m_formatContext);
    if (m_swrContext)         swr_free(&m_swrContext);
}

void Decoder::reset()
{
    m_pktAQueue  .reset();
    m_pktVQueue  .reset();
    m_frameAQueue.reset();
    m_frameVQueue.reset();

    m_seekTargetMs.store(0);
    m_abort       .store(true);
    m_seekReq     .store(false);
    m_isSeekV     .store(false);
    m_isSeekA     .store(false);
    m_Iframe      .store(false);
    m_preview     .store(false);

    m_duration         = -1;
    m_sampleRate       = -1;
    m_channels         = -1;
    m_videoStreamIndex = -1;
    m_audioStreamIndex = -1;
}

void Decoder::seek(qint64 posMs)
{
    m_seekReq     .store(true);
    m_seekTargetMs.store(static_cast<int64_t>(posMs));
}

bool Decoder::isSeeking() const
{
    return m_isSeekA.load() || m_isSeekV.load();
}

bool Decoder::seekInBuffer(int64_t posMs)
{
    QMutexLocker lockerV(&m_frameVQueue.mutex());
    QMutexLocker lockerA(&m_frameAQueue.mutex());

    bool Vok = m_frameVQueue.coversLocked(posMs);
    bool Aok = m_frameAQueue.coversLocked(posMs);

    if (Vok && Aok) {
        m_frameVQueue.dropBeforeLocked(posMs);
        m_frameAQueue.dropBeforeLocked(posMs);
        return true;
    }
    return false;
}

void Decoder::seekTo(int64_t posMs)
{
    if (!m_formatContext || m_videoStreamIndex < 0) {
        qDebug() << "seekTo: Not a video";
        return;
    }

    qint64 durationMs = getDuration();
    posMs = qBound<qint64>(static_cast<qint64>(0), posMs, durationMs);
    
    if (seekInBuffer(posMs))  return;
    
    m_isSeekV.store(true);
    m_isSeekA.store(true);

    // Stream
    AVStream *stream = m_formatContext->streams[m_videoStreamIndex];

    // From MS to TS
    int64_t targetTs = av_rescale_q(posMs, AVRational{1, 1000}, stream->time_base);

    // If there is a start time 
    if (stream->start_time != AV_NOPTS_VALUE) 
        targetTs += stream->start_time;

    // Seek
    int ret = avformat_seek_file(
        m_formatContext, m_videoStreamIndex,
        INT64_MIN, targetTs, targetTs,    // Range [INT64_MIN : targetTs : targetTs]
        AVSEEK_FLAG_BACKWARD                           // first I-frame
    );
    if (ret < 0) {
        qDebug() << "Seek file error: " << errorString(ret);
        ret = av_seek_frame(m_formatContext, m_videoStreamIndex, 
                    targetTs, AVSEEK_FLAG_BACKWARD
        );
        if (ret < 0) {
            qDebug() << "Seek frame error:" << errorString(ret);
            return;
        }
    }

    // Clear queues
    m_pktAQueue.clear();
    m_pktVQueue.clear();
    
    {
        std::lock_guard<std::mutex> lock(m_videoMtx);
        if (m_codecContextVideo) {
            avcodec_flush_buffers(m_codecContextVideo);
            m_frameVQueue.clear();
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_audioMtx);
        if (m_codecContextAudio) {
            avcodec_flush_buffers(m_codecContextAudio);
            m_frameAQueue.clear();

            // Rewind audio to first I-frame
            m_Iframe.store(true);
        }
    }

    m_preview.store(true);
}

bool Decoder::demuxShouldWait()
{
    constexpr int64_t durMs  = 5000;             // Max queue = 5 sec
    constexpr int64_t KBytes = 5 * 1024 * 1024;  // Max queue = 5 Mb

    if (m_pktVQueue.empty() || m_pktAQueue.empty()) {
        // MAX LIMIT
        if (m_pktVQueue.isFull(durMs * 3, KBytes * 3) || 
            m_pktAQueue.isFull(durMs * 3, KBytes * 3))  
            return true;
        return false;
    }
    // Default limit
    if (m_pktVQueue.isFull(durMs, KBytes) || 
        m_pktAQueue.isFull(durMs, KBytes))
        return true;
    return false;
}

QString Decoder::errorString(int ret)
{
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    return QString(errbuf);
}

int64_t Decoder::getFramePosMs(const AVFrame *frame, int streamIndex) const
{
    if (!frame || !m_formatContext) {
        qDebug() << "getFramePosMs: not a frame";
        return -1;
    }

    // Presentation Timestamp
    int64_t pts = frame->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) {
        qDebug() << "getFramePosMs: not a pts";
        return -1;
    }

    AVStream *stream = m_formatContext->streams[streamIndex];
    // If there is a start time
    if (stream->start_time != AV_NOPTS_VALUE)
        pts -= stream->start_time;
    
    // From TS to MS
    return av_rescale_q(pts, stream->time_base, AVRational{1, 1000});
}

AVFramePtr Decoder::cloneToSharedPtr(AVFrame *frame)
{
    AVFrame *dstFrame = av_frame_clone(frame);

    return AVFramePtr(dstFrame, AVFrameDeleter());
}

qint64 Decoder::getDuration()
{
    if (!m_formatContext) {
        qDebug() << "Decoder: can't send duration, formatContext is not init";
        return 0;
    }
    if (m_formatContext->duration == AV_NOPTS_VALUE) {
        qDebug() << "Decoder: can't send duration, formatContext is not duration";
        return 0;
    }
    return (m_formatContext->duration * 1000) / AV_TIME_BASE;
}

bool Decoder::getNextVFrame(videoFrame &vFrame)
{
    return m_frameVQueue.pop(vFrame);
}

int64_t Decoder::peekNextPosMs()
{
    return m_frameVQueue.peekPosMs();
}

bool Decoder::getNextAFrame(audioFrame &aFrame)
{
    return m_frameAQueue.pop(aFrame);
}

Decoder::~Decoder()
{
    clear();
    
    qDebug() << "Decoder destroy";
}