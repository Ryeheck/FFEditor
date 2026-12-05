#ifndef VIDEOWIDGET_H
#define VIDEOWIDGET_H

#include "Decoder.h"

#include <atomic>
#include <qopenglfunctions_3_3_core.h>
#include <qopengltexture.h>
#include <qopenglvertexarrayobject.h>
#include <qopenglwidget.h>
#include <QOpenGLBuffer>
#include <QOpenGLShaderProgram>
#include <QOpenGLTexture>
#include <QOpenGLVertexArrayObject>

class VideoWidget : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core
{
    Q_OBJECT

public:
    explicit VideoWidget(QWidget *parent = nullptr);
    ~VideoWidget() override;
    void initializeGL() override; 
    void resizeGL(int w, int h) override;
    void paintGL() override; 
    void setFrame(AVFramePtr frame);
public slots:
    

protected:
    

private:
    QOpenGLTexture *setTexture(int width = 1920, int height = 1080);
    void createTextures(int width, int height);
    void uploadFrame();
    void cleanupGL();

    QMutex m_frameMutex;

    // OpenGL
    QOpenGLTexture *m_tex[3] = {nullptr, nullptr, nullptr};
    AVFramePtr m_frame;
    std::atomic<bool> isNewFrame {false};

    QOpenGLBuffer            m_VertexBuf;
    QOpenGLVertexArrayObject m_vao;
    
    QOpenGLShaderProgram *m_program = nullptr;
    QOpenGLTexture       *m_texture = nullptr;
};


#endif // VIDEOWIDGET_H