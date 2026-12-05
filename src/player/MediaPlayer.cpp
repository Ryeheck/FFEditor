#include "MediaPlayer.h"
#include "AudioOutput.h"
#include "VideoWidget.h"
#include "Decoder.h"
#include "../EventBus.h"

#include <qboxlayout.h>
#include <qdebug.h>
#include <qlogging.h>
#include <qobject.h>
#include <QDebug>
#include <QImage>
#include <QTimer>
#include <qtypes.h>
#include <qwidget.h>

MediaPlayer::MediaPlayer(QWidget *parent)
    : QWidget(parent)
{
    m_renderTimer = new QTimer(this);
    m_video = new VideoWidget(this);
    
    QVBoxLayout *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->addSpacing(0);
    mainLayout->addWidget(m_video, 1);

    connect(m_renderTimer, &QTimer::timeout, this, &MediaPlayer::processNextFrame);
    connect(&EventBus::instance(), &EventBus::decoderFinished, this, &MediaPlayer::cleanupDecoder);

    setMouseTracking(true);
}

void MediaPlayer::processNextFrame()
{
    if (!m_decoder)  return;
    
    qint64 vPosMs = m_decoder->peekNextPosMs();
    if (vPosMs == -1) {
        // Queue empty, wait 5 ms 
        m_renderTimer->start(5);
        return;
    }

    qint64 aPosMs = m_audio ? m_audio->getAudioClockMs() : vPosMs;
    int diffMs    = vPosMs - aPosMs;

    videoFrame vFrame;

    /* Range [-50 ; 20] ms */
    // Videoframe is 50 ms behind
    if (diffMs < -50) {
        m_decoder->getNextVFrame(vFrame);
        m_renderTimer->start(0);
        return;
    }

    // Videoframe is 20 ms ahead
    if (diffMs > 20) {
        int delay = std::min(diffMs, 200);
        
        m_renderTimer->start(delay);
        return;
    }

    m_decoder->getNextVFrame(vFrame);
    
    // EOF
    if (!vFrame.frame) {
        stop();
        return;
    }

    // Preview
    if (vFrame.preview) {
        qDebug() << "Its preview!";
        
        m_video->setFrame(std::move(vFrame.frame));
        m_renderTimer->start(0);
    }
    
    // Everything is ok
    m_video->setFrame(std::move(vFrame.frame));
    emit EventBus::instance().positionChanged(aPosMs);
    
    // Next frame
    int nextDelay = m_renderMs; // Is default 
    qint64 vNextPos = m_decoder->peekNextPosMs();

    if (vNextPos) {
        nextDelay = vNextPos - vFrame.posMs;
    }

    int delay = std::max(1, nextDelay + diffMs);
    m_renderTimer->start(delay);
}

void MediaPlayer::cleanupDecoder()
{
    clear();

    if (m_decoder) {
        if (m_demuxThread.joinable())       m_demuxThread.join();
        if (m_videoDecodeThread.joinable()) m_videoDecodeThread.join();
        if (m_audioDecodeThread.joinable()) m_audioDecodeThread.join();
        
        m_decoder->deleteLater();
    }
    m_decoder = nullptr;
}

bool MediaPlayer::initDecoder()
{
    m_decoder = new Decoder(this);
    
    return true;
}

void MediaPlayer::cleanupAudio()
{
    // m_state

    if (m_audio) {
        m_audio->uninit();
        m_audio->deleteLater();
    }
    m_audio = nullptr;
    // m_state
}   

bool MediaPlayer::initAudio(int channels)
{
    m_audio = new AudioOutput(this);

    if (!m_decoder) {
        qDebug() << "Core: Decoder not init";
        return false;
    }
    if (!m_audio->init(m_decoder, -1, channels)) {
        qDebug() << "Core: Coulnd't init audio";
        return false;
    }
    if (!m_decoder->initAudio(channels)) {
        qDebug() << "Core: Decoder couldn't init audio";
        return false;
    }

    return true;
}

void MediaPlayer::stop()
{
    if (m_state == playbackState::Stopped)  return;
    m_state = playbackState::Stopped;
    
    if (m_renderTimer)  m_renderTimer->stop();
    if (m_decoder)      m_decoder->stop();
    if (m_audio)        m_audio->stop();

    emit EventBus::instance().playbackChanged(m_state);
}

void MediaPlayer::clear()
{
    stop();

    if (m_audio) {
        m_audio->uninit();  
        m_audio->reset();
    }
    if (m_decoder) {
        if (m_demuxThread.joinable())       m_demuxThread.join();
        if (m_videoDecodeThread.joinable()) m_videoDecodeThread.join();
        if (m_audioDecodeThread.joinable()) m_audioDecodeThread.join();

        m_decoder->clear();
        m_decoder->reset();
    }
    
}

bool MediaPlayer::loadVideo(const QString &path, withAudio audio) 
{
    cleanupAudio();
    clear();

    if (!m_decoder) {
        qDebug() << "Core: Init decoder..";
        if (!initDecoder())
            return false;
    }
    if (!m_decoder->loadSource(path)) {
        qDebug() << "Core: Couldn't open video file: " << path;
        clear();
        return false;
    }
    if (audio && !m_audio) {
        qDebug() << "Core: Init audio..";
        if (!initAudio())
            return false;
    }
    
    m_decoder->notify();
    
    m_demuxThread       = std::thread(&Decoder::demuxLoop, m_decoder);
    m_videoDecodeThread = std::thread(&Decoder::decodeVideoLoop, m_decoder);
    m_audioDecodeThread = std::thread(&Decoder::decodeAudioLoop, m_decoder);

    return true;
}

void MediaPlayer::play()
{
    if (m_state == playbackState::Playing) return;
    m_state = playbackState::Playing;

    if (m_decoder) {
        qDebug() << "Core: Decoder start..";
        m_decoder->resume();
    } else {
        qDebug() << "Core: Decoder not init";
        // int ret = initDecoder();
        return;
    }
    if (m_renderTimer) {
        qDebug() << "Core: Timer start..";
        qDebug() << "Core: Decoder start..";
        m_renderTimer->start(m_renderMs);
    } else {
        qDebug() << "Core: Timer not init";
        // int ret = initTimer();
        return;
    }
    if (m_audio) {
        qDebug() << "Core: Audio start..";
        m_audio->start();        
    } else {
        qDebug() << "Core: Audio not init";
        // int ret = initAudio();
    }

    emit EventBus::instance().playbackChanged(m_state);
}

void MediaPlayer::playPause()
{
    if (m_state == playbackState::Playing)
        pause();
    else if (m_state == playbackState::Paused)
        play();
}

void MediaPlayer::pause() 
{  
    if (m_state == playbackState::Paused) return;
    m_state = playbackState::Paused;

    if (m_renderTimer)
        m_renderTimer->stop();
    if (m_decoder)
        m_decoder->pause();
    if (m_audio)
        m_audio->stop();
    

    emit EventBus::instance().playbackChanged(m_state);
}

void MediaPlayer::editStart()
{
    qDebug() << "Comming soon!";
    play();
}

MediaPlayer::~MediaPlayer()
{
    clear();

    cleanupAudio();
    cleanupDecoder();

    qDebug() << "MediaPlayer destroyed";
}