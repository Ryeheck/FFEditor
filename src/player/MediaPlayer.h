#ifndef MEDIAPLAYER_H
#define MEDIAPLAYER_H

#include "AudioOutput.h"
#include "Decoder.h"
#include "VideoWidget.h"

#include <QImage>
#include <QThread>
#include <QTimer>
#include <qobject.h>
#include <qtypes.h>
#include <qwidget.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

enum class playbackState {
    Stopped,
    Playing,
    Paused
};

enum withAudio {
    No,
    Yes
};

class MediaPlayer : public QWidget
{
    Q_OBJECT

public:
    explicit MediaPlayer(QWidget *parent = nullptr);
    ~MediaPlayer() override;


    bool loadVideo(const QString &path, withAudio audio = withAudio::Yes);
    void pause();
    void play();
    void stop();
    void playPause();
    void clear();
    void editStart();
public slots:

private slots:


private:
    bool initAudio(int channels = 2);
    bool initDecoder();
    void cleanupDecoder();
    void cleanupAudio();
    void processNextFrame();

    std::thread m_demuxThread;
    std::thread m_videoDecodeThread;
    std::thread m_audioDecodeThread;

    AudioOutput *m_audio  = nullptr;
    Decoder *m_decoder    = nullptr; 
    QTimer *m_renderTimer = nullptr;
    VideoWidget *m_video  = nullptr;

    playbackState m_state = playbackState::Stopped;
    
    int m_renderMs = 16;
};

#endif // MEDIAPLAYER_H