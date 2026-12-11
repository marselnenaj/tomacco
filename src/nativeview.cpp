#include "nativeview.h"
#include <QSGSimpleTextureNode>
#include <QQuickWindow>
#include <QJsonDocument>
#include <QMutex>
#include <QSignalBlocker>
#include <QCoreApplication>
#include <QMutexLocker>
#include <QMouseEvent>
#include <QKeyEvent>
#include <QtEndian>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

// All decoding and socket reads run off the GUI thread. Only the newest decoded
// frame crosses threads, bounding memory even when rendering is temporarily busy.
class VideoDecoder final : public QObject {
    Q_OBJECT
public:
    QImage takeFrame() {QMutexLocker lock(&mutex);notified=false;return latest;}
    void stop() {
        if(simfbTimer){simfbTimer->stop();simfbTimer->deleteLater();simfbTimer=nullptr;}
        unmapSimfb();
        if(socket){socket->disconnect(this);socket->abort();socket->deleteLater();socket=nullptr;}
        avcodec_free_context(&codec);av_parser_close(parser);parser=nullptr;
        av_frame_free(&frame);av_frame_free(&pendingFrame);av_packet_free(&packet);sws_freeContext(scaler);scaler=nullptr;
        buffer.clear();prefix.clear();for(auto &image:pool)image={};QMutexLocker lock(&mutex);latest={};notified=false;
    }
    void start(const QString &path,quint64 generation,const QString &format,bool completeFrames,const QString &simfbRingPath={}) {
        stop();epoch=generation;
        if(format=="simfb" && !simfbRingPath.isEmpty()) {
            simfbPath=simfbRingPath;simfbLastSeq=0;simfbStampClock.invalidate();simfbStatClock.invalidate();
            if(!mapSimfb()){fail(QCoreApplication::translate("NativeView","Simulator frame ring is unavailable"));return;}
            simfbTimer=new QTimer(this);simfbTimer->setInterval(8);
            connect(simfbTimer,&QTimer::timeout,this,[this]{pollSimfb();});
            simfbTimer->start();
            pollSimfb();
            return;
        }
        if(path.isEmpty())return;
        jpeg=format=="mjpeg";framed=completeFrames;
        auto id=jpeg?AV_CODEC_ID_MJPEG:AV_CODEC_ID_H264;
        codec=avcodec_alloc_context3(avcodec_find_decoder(id));
        if(!jpeg && !framed)parser=av_parser_init(id);
        frame=av_frame_alloc();pendingFrame=av_frame_alloc();packet=av_packet_alloc();
        if(!codec || (!jpeg && !framed && !parser) || !frame || !pendingFrame || !packet){fail(QCoreApplication::translate("NativeView","The video decoder could not be initialized"));return;}
        codec->thread_count=2;codec->thread_type=FF_THREAD_SLICE;codec->flags|=AV_CODEC_FLAG_LOW_DELAY;
        if(avcodec_open2(codec,avcodec_find_decoder(id),nullptr)<0){fail(QCoreApplication::translate("NativeView","Video decoder not available"));return;}
        socket=new QLocalSocket(this);socket->setReadBufferSize(32*1024*1024);
        connect(socket,&QLocalSocket::readyRead,this,[this]{read();});
        connect(socket,&QLocalSocket::disconnected,this,[this]{fail(QCoreApplication::translate("NativeView","Connection to the runtime ended"));});
        connect(socket,&QLocalSocket::errorOccurred,this,[this]{fail(socket->errorString());});
        socket->connectToServer(path,QIODevice::ReadOnly);
    }
signals:
    void ready(quint64 generation);
    void failed(quint64 generation,const QString &message);
private:
    void fail(const QString &message) {emit failed(epoch,message);}
    void read() {
        buffer+=socket->readAll();
        qsizetype offset=0;
        while(buffer.size()-offset>=4) {
            auto size=qFromBigEndian<quint32>(reinterpret_cast<const uchar *>(buffer.constData()+offset));
            if(!size || size>16*1024*1024){fail(QCoreApplication::translate("NativeView","Invalid video packet size"));socket->abort();return;}
            if(buffer.size()-offset<qsizetype(size)+4)break;
            QByteArray data=buffer.mid(offset+4,size);offset+=size+4;
            if(framed && !jpeg) {
                bool picture=false;
                for(qsizetype i=0;i+3<data.size();++i) {
                    if(data[i]==0 && data[i+1]==0 && data[i+2]==1) {
                        int type=uchar(data[i+3])&31;
                        if(type>=1 && type<=5){picture=true;break;}
                    }
                }
                // scrcpy already provides complete access units. A streaming
                // parser would hold each picture until the next one arrived,
                // leaving an idle screen one frame behind the actual device.
                if(!picture) {if(prefix.size()+data.size()<=1024*1024)prefix+=data;else prefix.clear();continue;}
                if(!prefix.isEmpty()){data.prepend(prefix);prefix.clear();}
                size=data.size();
            }
            data.resize(size+AV_INPUT_BUFFER_PADDING_SIZE,0);
            auto *cursor=reinterpret_cast<uint8_t *>(data.data());int remaining=int(size);
            if(jpeg || framed){packet->data=cursor;packet->size=remaining;decode();continue;}
            while(remaining>0) {
                uint8_t *output=nullptr;int outputSize=0;
                int consumed=av_parser_parse2(parser,codec,&output,&outputSize,cursor,remaining,AV_NOPTS_VALUE,AV_NOPTS_VALUE,0);
                if(consumed<0){fail(QCoreApplication::translate("NativeView","The H.264 data could not be read"));return;}
                cursor+=consumed;remaining-=consumed;
                if(outputSize) {packet->data=output;packet->size=outputSize;decode();}
                if(!consumed && !outputSize)break;
            }
        }
        if(offset)buffer.remove(0,offset);
        present();
    }
    void decode() {
        int result=avcodec_send_packet(codec,packet);
        if(result<0 && result!=AVERROR(EAGAIN))return;
        while(avcodec_receive_frame(codec,frame)==0) {
            if(frame->width<1 || frame->height<1 || frame->width>16384 || frame->height>16384 || qint64(frame->width)*frame->height>40000000){fail(QCoreApplication::translate("NativeView","Frame resolution outside the limits"));return;}
            // Decode dependencies, but convert/upload only the newest picture
            // from this socket batch. This also applies to future iOS streams.
            av_frame_unref(pendingFrame);av_frame_move_ref(pendingFrame,frame);
        }
    }
    void present() {
            auto *frame=pendingFrame;if(!frame || !frame->data[0])return;
            scaler=sws_getCachedContext(scaler,frame->width,frame->height,AVPixelFormat(frame->format),frame->width,frame->height,AV_PIX_FMT_RGBA,SWS_FAST_BILINEAR,nullptr,nullptr,nullptr);
            if(!scaler){fail(QCoreApplication::translate("NativeView","The video frame could not be converted"));return;}
            // swscale's vectorized converters need aligned scanlines and tail
            // padding. QImage's tightly packed allocation is insufficient for
            // some widths (e.g. a 1080-pixel Android display with AVX-512).
            const int stride=(frame->width*4+63)&~63;
            QImage *slot=nullptr;
            for(auto &candidate:pool)if(candidate.isNull() || candidate.isDetached()){slot=&candidate;break;}
            // If all three images are still in use, retain the newest YUV frame
            // for the next batch instead of building an unbounded render queue.
            if(!slot){if(!presentScheduled){presentScheduled=true;QTimer::singleShot(4,this,[this]{presentScheduled=false;present();});}return;}
            if(slot->size()!=QSize(frame->width,frame->height)) {
                auto *pixels=static_cast<uchar *>(av_mallocz(qsizetype(stride)*(frame->height+1)+AV_INPUT_BUFFER_PADDING_SIZE));
                if(!pixels){fail(QCoreApplication::translate("NativeView","Not enough memory for the video frame"));return;}
                *slot=QImage(pixels,frame->width,frame->height,stride,QImage::Format_RGBA8888,[](void *p){av_free(p);},pixels);
            }
            auto &image=*slot;
            uint8_t *planes[]={image.bits(),nullptr,nullptr,nullptr};int strides[]={int(image.bytesPerLine()),0,0,0};
            sws_scale(scaler,frame->data,frame->linesize,0,frame->height,planes,strides);
            av_frame_unref(pendingFrame);
            bool notify=false;{QMutexLocker lock(&mutex);latest=image;if(!notified){notified=true;notify=true;}}
            if(notify)emit ready(epoch);
    }
    void unmapSimfb() {
        if(simfbPtr && simfbLen){munmap(simfbPtr,simfbLen);}
        simfbPtr=nullptr;simfbLen=0;simfbWritable=false;simfbDev=0;simfbIno=0;
    }
    bool mapSimfb() {
        const auto encoded=simfbPath.toLocal8Bit();
        struct stat st{};
        if(::stat(encoded.constData(),&st)!=0 || st.st_size<4096){unmapSimfb();return false;}
        if(simfbPtr && simfbDev==st.st_dev && simfbIno==st.st_ino && simfbLen==size_t(st.st_size))return true;
        unmapSimfb();
        bool writable=true;
        int fd=::open(encoded.constData(),O_RDWR|O_CLOEXEC);
        if(fd<0){writable=false;fd=::open(encoded.constData(),O_RDONLY|O_CLOEXEC);}
        if(fd<0)return false;
        void *p=::mmap(nullptr,size_t(st.st_size),writable?(PROT_READ|PROT_WRITE):PROT_READ,MAP_SHARED,fd,0);
        ::close(fd);
        if(p==MAP_FAILED)return false;
        simfbPtr=static_cast<uint8_t *>(p);simfbLen=size_t(st.st_size);simfbWritable=writable;
        simfbDev=st.st_dev;simfbIno=st.st_ino;
        return true;
    }
    void stampSimfbWant() {
        if(!simfbPtr || !simfbWritable || simfbLen<64)return;
        if(simfbStampClock.isValid() && simfbStampClock.elapsed()<500)return;
        struct timespec ts{};
        if(::clock_gettime(CLOCK_REALTIME,&ts)!=0)return;
        const uint64_t target=uint64_t(ts.tv_sec)*1000000000ULL+uint64_t(ts.tv_nsec)+3000000000ULL;
        const uint64_t le=qToLittleEndian(target);
        std::memcpy(simfbPtr+48,&le,sizeof(le));
        std::atomic_thread_fence(std::memory_order_release);
        simfbStampClock.restart();
    }
    void pollSimfb() {
        if(!simfbStatClock.isValid() || simfbStatClock.elapsed()>=1000){simfbStatClock.restart();if(!mapSimfb())return;}
        if(!simfbPtr || simfbLen<4096)return;
        stampSimfbWant();
        static constexpr uint32_t Magic=0x52424653u; // 'SFBR' little-endian
        uint32_t magic=0;std::memcpy(&magic,simfbPtr,4);
        if(qFromLittleEndian(magic)!=Magic)return;
        uint64_t seq=0;std::memcpy(&seq,simfbPtr+32,8);seq=qFromLittleEndian(seq);
        if(!seq || seq==simfbLastSeq)return;
        uint32_t nslots=0,slotBytes=0;
        std::memcpy(&nslots,simfbPtr+8,4);nslots=qFromLittleEndian(nslots);
        std::memcpy(&slotBytes,simfbPtr+12,4);slotBytes=qFromLittleEndian(slotBytes);
        if(!nslots || nslots>64 || !slotBytes)return;
        for(int attempt=0;attempt<3;++attempt) {
            std::atomic_thread_fence(std::memory_order_acquire);
            uint32_t latestIdx=0;std::memcpy(&latestIdx,simfbPtr+40,4);latestIdx=qFromLittleEndian(latestIdx);
            if(latestIdx>=nslots)return;
            const size_t sh=64+size_t(latestIdx)*32;
            uint64_t seq1=0;uint32_t w=0,h=0,stride=0;
            std::memcpy(&seq1,simfbPtr+sh,8);seq1=qFromLittleEndian(seq1);
            if(!seq1)return;
            std::memcpy(&w,simfbPtr+sh+16,4);w=qFromLittleEndian(w);
            std::memcpy(&h,simfbPtr+sh+20,4);h=qFromLittleEndian(h);
            std::memcpy(&stride,simfbPtr+sh+24,4);stride=qFromLittleEndian(stride);
            if(!w || !h || w>16384 || h>16384 || stride<w*4 || qint64(w)*h>40000000)return;
            const size_t dataOff=4096+size_t(latestIdx)*size_t(slotBytes);
            const size_t needed=size_t(stride)*size_t(h);
            if(needed>slotBytes || dataOff+needed>simfbLen)return;
            QImage *slot=nullptr;
            for(auto &candidate:pool)if(candidate.isNull() || candidate.isDetached()){slot=&candidate;break;}
            if(!slot)return;
            if(slot->size()!=QSize(int(w),int(h)) || slot->format()!=QImage::Format_RGB32) {
                *slot=QImage(int(w),int(h),QImage::Format_RGB32);
                if(slot->isNull())return;
            }
            const uint8_t *src=simfbPtr+dataOff;
            const size_t dstStride=size_t(slot->bytesPerLine());
            const size_t rowCopy=size_t(w)*4;
            if(dstStride==size_t(stride)) {
                std::memcpy(slot->bits(),src,needed);
            } else {
                for(uint32_t y=0;y<h;++y)
                    std::memcpy(slot->scanLine(int(y)),src+size_t(y)*size_t(stride),rowCopy);
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t seq2=0;std::memcpy(&seq2,simfbPtr+sh,8);seq2=qFromLittleEndian(seq2);
            if(seq1==seq2) {
                simfbLastSeq=seq1;
                bool notify=false;{QMutexLocker lock(&mutex);latest=*slot;if(!notified){notified=true;notify=true;}}
                if(notify)emit ready(epoch);
                return;
            }
        }
    }
    QLocalSocket *socket=nullptr;
    QTimer *simfbTimer=nullptr;
    QString simfbPath;
    uint8_t *simfbPtr=nullptr;
    size_t simfbLen=0;
    bool simfbWritable=false;
    dev_t simfbDev=0;
    ino_t simfbIno=0;
    uint64_t simfbLastSeq=0;
    QElapsedTimer simfbStampClock,simfbStatClock;
    QByteArray buffer;
    AVCodecContext *codec=nullptr;
    AVCodecParserContext *parser=nullptr;
    AVFrame *frame=nullptr;
    AVFrame *pendingFrame=nullptr;
    AVPacket *packet=nullptr;
    SwsContext *scaler=nullptr;
    QMutex mutex;QImage latest;bool notified=false;quint64 epoch=0;
    bool jpeg=false,framed=false,presentScheduled=false;
    QByteArray prefix;
    QImage pool[3];
};

// ---- AirPlay gesture tuning: the desktop's share of it. The pointer's own
// timings are in the runtime (native/runtime/airplay.rs). Distances are
// shares of the picture. Where a number comes from Jalrux's iphone-control
// (MIT, https://github.com/Jalrux/iphone-control, geometry.py, measured on an
// iPhone 15 Pro with iOS 26.5.2), it says so. Android and WebDriverAgent
// sessions use none of this. ----
// A press this close to an edge of the picture goes down on the edge itself,
// where iOS starts its edge gestures: up from the home indicator, down from
// the top corners, back from the left. The bands are thinner than anything an
// app puts there (the home indicator's strip is 34 points of 852, a control
// at least 44 points wide), so a tap in them still hits what it would have.
static constexpr double EdgeBandBottom=.02,EdgeBandTop=.015,EdgeBandSide=.015;
// How far inside the edge such a press lands: the 1 to 2 points at which
// WebDriverAgent's edge swipes start (geometry.py back_swipe, edge_swipe).
static constexpr double EdgeInset=.002;
// The wheel scrolls by dragging a finger. It goes down inside this middle part
// of the picture, because a drag that starts lower goes Home and one that
// starts higher opens Notification Center (geometry.py scroll: 12 % from the
// top and bottom, 5 % from the sides).
static constexpr double ScrollSafeX=.05,ScrollSafeY=.12;
// The finger goes down only once a wheel burst is longer than this. A shorter
// drag stays inside iOS's touch slop of about 10 points and would be a tap on
// whatever is under the pointer (geometry.py MIN_SCROLL_PT: 20 points of 852).
static constexpr double ScrollSlop=.025;
// The finger lifts this long after the last wheel event: at rest, so the list
// stops where it was scrolled to and does not fling. The runtime needs 120 ms
// between the last move and the lift for that (its REST, geometry.py
// REST_HOLD_MS), and the last move goes out up to one 16 ms wheel frame after
// the last event. A touchpad that says its fingers left lifts at once and
// keeps its fling. Other transports keep their 100 ms.
static constexpr int WheelRestMs=140,WheelEndMs=100;

// Where a press at (x, y), 0..1 of the picture, goes down: on the edge when it
// is within that edge's band.
static QPointF edgeSnapped(double x,double y) {
    if(x<EdgeBandSide)x=EdgeInset;else if(x>1-EdgeBandSide)x=1-EdgeInset;
    if(y<EdgeBandTop)y=EdgeInset;else if(y>1-EdgeBandBottom)y=1-EdgeInset;
    return {x,y};
}
// Where the wheel's finger goes down for a pointer at `point`: as near to it
// as the safe middle of `rect` allows.
static QPointF scrollStart(const QPointF &point,const QRectF &rect) {
    const double mx=rect.width()*ScrollSafeX,my=rect.height()*ScrollSafeY;
    return {std::clamp(point.x(),rect.left()+mx,rect.right()-mx),std::clamp(point.y(),rect.top()+my,rect.bottom()-my)};
}

NativeView::NativeView(QQuickItem *parent):QQuickItem(parent),m_decoder(new VideoDecoder) {
    // The left button is the finger; the back button is back where the
    // session offers it (mousePressEvent ignores it everywhere else).
    setFlag(ItemHasContents);setAcceptedMouseButtons(Qt::LeftButton|Qt::BackButton);setActiveFocusOnTab(true);
    m_clock.start();
    m_decoder->moveToThread(&m_thread);
    connect(&m_thread,&QThread::finished,m_decoder,&QObject::deleteLater);
    connect(m_decoder,&VideoDecoder::ready,this,[this](quint64 generation){
        if(generation!=m_generation)return;
        const auto previousSize=m_image.size();m_image=m_decoder->takeFrame();if(m_image.isNull())return;
        if(previousSize!=m_image.size()){emit sourceSizeChanged();emit contentRectChanged();}
        ++m_frames;m_dirty=true;if(m_state!="live"){m_state="live";m_error.clear();emit stateChanged();}emit frameChanged();update();
    });
    connect(m_decoder,&VideoDecoder::failed,this,[this](quint64 generation,const QString &error){if(generation!=m_generation)return;m_state="disconnected";m_error=error;emit stateChanged();});
    m_thread.start();
    m_statistics.setInterval(1000);connect(&m_statistics,&QTimer::timeout,this,[this]{m_fps=double(m_frames-m_previousFrames);m_previousFrames=m_frames;emit statisticsChanged();});m_statistics.start();
    m_wheelFrame.setSingleShot(true);m_wheelFrame.setInterval(16);
    connect(&m_wheelFrame,&QTimer::timeout,this,&NativeView::flushWheel);
    m_wheelEnd.setSingleShot(true);m_wheelEnd.setInterval(WheelEndMs);
    connect(&m_wheelEnd,&QTimer::timeout,this,&NativeView::finishWheel);
    connect(this,&QQuickItem::visibleChanged,this,[this]{if(!isVisible())finishWheel();});
    m_inputTimeout.setSingleShot(true);m_inputTimeout.setInterval(5000);
    connect(&m_inputTimeout,&QTimer::timeout,this,[this]{emit inputError(QCoreApplication::translate("NativeView","The input was not confirmed"));finishInput();});
    connect(&m_control,&QLocalSocket::connected,this,[this]{
        if(m_inputs.isEmpty())return;
        m_control.write(QJsonDocument(QJsonObject{{"operation","input"},{"arguments",m_inputs.head()}}).toJson(QJsonDocument::Compact)+'\n');
    });
    connect(&m_control,&QLocalSocket::readyRead,this,[this]{
        m_response+=m_control.readAll();if(m_response.size()>2*1024*1024){emit inputError(QCoreApplication::translate("NativeView","The runtime response is too large"));finishInput();return;}
        if(!m_response.contains('\n'))return;
        auto response=QJsonDocument::fromJson(m_response).object();
        if(!response.value("ok").toBool()){const auto error=response.value("error").toObject();emit inputError(error.value("message").toString(QCoreApplication::translate("NativeView","Input failed")),error.value("code").toString());}
        finishInput();
    });
    connect(&m_control,&QLocalSocket::errorOccurred,this,[this]{emit inputError(m_control.errorString());finishInput();});
}
NativeView::~NativeView() {QMetaObject::invokeMethod(m_decoder,[this]{m_decoder->stop();},Qt::BlockingQueuedConnection);m_thread.quit();m_thread.wait();}
void NativeView::setSession(const QVariantMap &session) {
    if(m_session==session)return;
    // Audio/status counters change independently of the display transport.
    // Keep the decoder, input queue and last frame alive for the same stream.
    bool sameStream=!session.value("session").toString().isEmpty();
    for(const auto *key:{"session","platform","status","video_socket","control_socket","codec","packetization","transport","simfb_ring"})
        sameStream=sameStream && m_session.value(key)==session.value(key);
    if(sameStream){m_session=session;updatePointerCursor();emit sessionChanged();return;}
    m_wheelFrame.stop();m_wheelEnd.stop();m_wheelActive=false;m_wheelDelta={};
    m_session=session;m_inputs.clear();m_inputTimeout.stop();{QSignalBlocker block(m_control);m_control.abort();}m_pressed=false;m_hasTouch=false;
    m_image={};m_frames=0;m_previousFrames=0;m_fps=0;m_dirty=true;m_error.clear();
    auto socket=session.value("video_socket").toString();
    auto simfbRing=session.value("simfb_ring").toString();
    auto format=session.value("codec").toString();
    m_state=(socket.isEmpty() && !(format=="simfb" && !simfbRing.isEmpty()))?"disconnected":"connecting";
    // A Bluetooth pointer follows the mouse without a button pressed too.
    setAcceptHoverEvents(pointerFollowsHover());
    m_wheelEnd.setInterval(pointerFollowsHover()?WheelRestMs:WheelEndMs);
    m_edgeShift={};m_altGr=false;
    updatePointerCursor();
    const auto generation=++m_generation;
    bool framed=session.value("packetization")=="access-unit" || session.value("transport").toString().startsWith("adb/scrcpy");
    QMetaObject::invokeMethod(m_decoder,[this,socket,generation,format,framed,simfbRing]{m_decoder->start(socket,generation,format,framed,simfbRing);},Qt::QueuedConnection);
    emit sessionChanged();emit stateChanged();emit frameChanged();emit sourceSizeChanged();emit contentRectChanged();update();
}
QRectF NativeView::contentRect() const {
    if(m_image.isNull())return {};
    QSizeF size=m_image.size();size.scale(boundingRect().size(),Qt::KeepAspectRatio);
    return QRectF((width()-size.width())/2,(height()-size.height())/2,size.width(),size.height());
}
QSGNode *NativeView::updatePaintNode(QSGNode *old,UpdatePaintNodeData *) {
    auto *node=static_cast<QSGSimpleTextureNode *>(old);
    if(m_image.isNull()){delete node;return nullptr;}
    if(!node){node=new QSGSimpleTextureNode;node->setOwnsTexture(true);m_dirty=true;}
    // setOwnsTexture(true) makes setTexture release the previous texture itself.
    if(m_dirty){node->setTexture(window()->createTextureFromImage(m_image));m_dirty=false;}
    node->setFiltering(QSGTexture::Linear);node->setRect(contentRect());return node;
}
void NativeView::geometryChange(const QRectF &now,const QRectF &before) {QQuickItem::geometryChange(now,before);emit contentRectChanged();update();}
void NativeView::sendInput(QVariantMap arguments) {
    if(m_session.value("session").toString().isEmpty())return;
    arguments["session"]=m_session.value("session");
    if(!m_image.isNull()){arguments["width"]=m_image.width();arguments["height"]=m_image.height();}
    auto request=QJsonObject::fromVariantMap(arguments);
    const auto phase=arguments.value("phase").toString();
    if((phase=="move" || phase=="hover") && m_inputs.size()>1 && m_inputs.last().value("phase")==phase)m_inputs.last()=request;
    else if(m_inputs.size()<256)m_inputs.enqueue(request);
    else {emit inputError(QCoreApplication::translate("NativeView","Too many pending inputs"));return;}
    if(m_inputs.size()==1 && !m_inputTimeout.isActive())nextInput();
}
void NativeView::nextInput() {
    // A new input can arrive between finishing one request and the queued
    // call that starts the next; the request already under way stays alone.
    if(m_inputs.isEmpty() || m_control.state()!=QLocalSocket::UnconnectedState)return;
    m_response.clear();m_inputTimeout.start();m_control.connectToServer(m_session.value("control_socket").toString());
}
void NativeView::finishInput() {m_inputTimeout.stop();m_control.abort();m_response.clear();if(!m_inputs.isEmpty())m_inputs.dequeue();QTimer::singleShot(0,this,[this]{nextInput();});}
void NativeView::touch(const QPointF &point,const QString &phase) {
    auto rect=contentRect();if(rect.isEmpty())return;
    m_lastPoint=point;
    m_lastTarget={std::clamp((point.x()-rect.x())/rect.width(),0.0,1.0),std::clamp((point.y()-rect.y())/rect.height(),0.0,1.0)};m_hasTouch=true;
    if(!pointerFollowsHover()){sendInput({{"action","touch"},{"phase",phase},{"x",m_lastTarget.x()},{"y",m_lastTarget.y()}});return;}
    // A press in an edge band goes down on the edge, and the rest of that
    // touch is shifted by as much: a click still lifts where it pressed and
    // stays a tap, and a drag keeps its length.
    QPointF at=m_lastTarget;
    if(phase=="down"){const auto snapped=edgeSnapped(at.x(),at.y());m_edgeShift=snapped-at;at=snapped;}
    else if(phase!="hover")at={std::clamp(at.x()+m_edgeShift.x(),0.0,1.0),std::clamp(at.y()+m_edgeShift.y(),0.0,1.0)};
    if(phase=="up" || phase=="cancel")m_edgeShift={};
    // "t": when the mouse did this. Requests wait for one another, so the
    // runtime cannot tell from their arrival how long the pointer rested
    // before the button came up, which decides between a fling and a stop.
    sendInput({{"action","touch"},{"phase",phase},{"x",at.x()},{"y",at.y()},{"t",double(m_clock.elapsed())}});
}
bool NativeView::offersKey(const QString &name) const {
    return m_session.value("input_capabilities").toMap().value("keys").toList().contains(name);
}
// The capability says how the phone types them; a session that does not
// report it gets characters as before.
bool NativeView::typesPhysicalKeys() const {
    const auto scancode=m_session.value("input_capabilities").toMap().value("scancode");
    return scancode.isValid() && scancode.toBool();
}
// Back where it is a gesture, as on an iPhone over AirPlay: the runtime plays
// one swipe in from the left edge at its own pace. Not while a finger is down.
void NativeView::backSwipe() {
    if(m_pressed || contentRect().isEmpty())return;
    finishWheel();
    sendInput({{"action","key"},{"key","back"}});
}
void NativeView::insertText(const QString &text) {
    if(!m_hasTouch){emit inputError(QCoreApplication::translate("NativeView","Click the text field in the app first"));return;}
    sendInput({{"action",m_session.value("platform")=="ios"?"fill":"text"},{"text",text},{"x",m_lastTarget.x()},{"y",m_lastTarget.y()}});
}
void NativeView::beginTouch(const QPointF &point) {if(contentRect().isEmpty())return;finishWheel();forceActiveFocus();m_pressed=true;touch(point,"down");}
void NativeView::moveTouch(const QPointF &point) {if(m_pressed)touch(point,"move");}
void NativeView::endTouch(const QPointF &point) {if(m_pressed)touch(point,"up");m_pressed=false;}
void NativeView::cancelTouch() {if(m_pressed)touch(m_lastPoint,"cancel");m_pressed=false;}
void NativeView::mousePressEvent(QMouseEvent *e) {
    if(!contentRect().contains(e->position())){e->ignore();return;}
    if(e->button()==Qt::BackButton && pointerFollowsHover() && offersKey("back")){backSwipe();e->accept();return;}
    if(e->button()!=Qt::LeftButton){e->ignore();return;}
    beginTouch(e->position());e->accept();
}
void NativeView::mouseMoveEvent(QMouseEvent *e) {moveTouch(e->position());e->accept();}
// The back button coming up must not lift a finger the left button holds.
void NativeView::mouseReleaseEvent(QMouseEvent *e) {if(e->button()==Qt::LeftButton)endTouch(e->position());e->accept();}
void NativeView::mouseUngrabEvent() {cancelTouch();}
bool NativeView::pointerFollowsHover() const {return m_session.value("transport")=="wifi/airplay";}
// The phone moves its own pointer by relative steps with its own acceleration,
// so a second, desktop cursor over the picture would only drift from it. While
// the phone listens, the picture's pointer is the only one.
void NativeView::updatePointerCursor() {
    const bool phonePointer=pointerFollowsHover() && m_session.value("bluetooth").toMap().value("listening").toBool();
    if(phonePointer)setCursor(Qt::BlankCursor);else unsetCursor();
}
bool NativeView::saveFrame(const QString &path) const {return !m_image.isNull() && m_image.save(path,"PNG");}
void NativeView::hoverMoveEvent(QHoverEvent *e) {
    // Wheel scrolling holds a synthetic finger too, or is about to (a burst
    // still within the tap slop). Letting hover through would drag that
    // finger back to the desktop cursor between wheel moves.
    const bool wheeling=m_wheelActive || !m_wheelDelta.isNull();
    if(pointerFollowsHover() && !m_pressed && !wheeling && contentRect().contains(e->position()))touch(e->position(),"hover");
    e->accept();
}
// Leaving the picture without a button: the phone's pointer stays where it is
// and the next entry moves it from there, not by the jump across the window.
void NativeView::hoverLeaveEvent(QHoverEvent *e) {
    if(pointerFollowsHover() && !m_pressed && !m_wheelActive && m_wheelDelta.isNull() && m_hasTouch)touch(m_lastPoint,"cancel");
    e->accept();
}
// The physical key: on Wayland and X11 the native scan code is the XKB
// keycode, the Linux evdev code plus 8. 0 when there is none, such as for a
// synthesized event.
static int evdevCode(const QKeyEvent *e) {return e->nativeScanCode()>8?int(e->nativeScanCode())-8:0;}
static constexpr int RightAlt=100;
static bool isModifierKey(int code) {
    switch(code){case 29:case 42:case 54:case 56:case 97:case RightAlt:case 125:case 126:return true;default:return false;}
}
void NativeView::keyPressEvent(QKeyEvent *e) {
    if(typesPhysicalKeys()) {
        const auto modifiers=e->modifiers()&~Qt::KeypadModifier;
        const int code=evdevCode(e);
        if(code==RightAlt)m_altGr=true;
        // Ctrl and Super stay with the desktop: its shortcuts, such as the
        // phone's Home on Ctrl+Shift+H, and the window's own.
        if(modifiers&(Qt::ControlModifier|Qt::MetaModifier)){e->ignore();return;}
        // A modifier on its own types nothing; it goes along with the next key.
        if(isModifierKey(code)){e->accept();return;}
        if(code) {
            // The key itself, not its character: the phone's hardware-keyboard
            // layout makes the character, so z, y and umlauts come out right
            // when it matches the PC's. Modifiers go as the HID modifier byte.
            // Escape and Home are keys like any other here: the phone's Home
            // is Ctrl+Shift+H, not Pos1, which moves the cursor in a field.
            int hid=0;
            if(modifiers&Qt::ShiftModifier)hid|=0x02;
            if(modifiers&Qt::AltModifier)hid|=0x04;
            if(m_altGr || modifiers&Qt::GroupSwitchModifier)hid|=0x40;
            sendInput({{"action","scancode"},{"code",code},{"modifiers",hid}});
            e->accept();return;
        }
    }
    static const QHash<int,QString> keys={{Qt::Key_Return,"enter"},{Qt::Key_Enter,"enter"},{Qt::Key_Backspace,"backspace"},{Qt::Key_Delete,"delete"},{Qt::Key_Escape,"escape"},{Qt::Key_Tab,"tab"},{Qt::Key_Left,"left"},{Qt::Key_Right,"right"},{Qt::Key_Up,"up"},{Qt::Key_Down,"down"},{Qt::Key_Home,"home"}};
    if(keys.contains(e->key()))sendInput({{"action","key"},{"key",keys[e->key()]}});
    else if(!e->text().isEmpty() && !(e->modifiers()&(Qt::ControlModifier|Qt::AltModifier|Qt::MetaModifier)))sendInput({{"action","text"},{"text",e->text()}});
    else {e->ignore();return;}e->accept();
}
void NativeView::keyReleaseEvent(QKeyEvent *e) {if(evdevCode(e)==RightAlt)m_altGr=false;e->ignore();}
// A release that goes to another window would leave AltGr held here.
void NativeView::focusOutEvent(QFocusEvent *e) {m_altGr=false;QQuickItem::focusOutEvent(e);}
void NativeView::wheelEvent(QWheelEvent *e) {
    const auto rect=contentRect();
    // Ctrl+wheel belongs to whatever surrounds the device, such as the zoom of
    // its own window.
    if(m_pressed || !rect.contains(e->position()) || e->modifiers().testFlag(Qt::ControlModifier)){e->ignore();return;}
    // One continuous gesture per wheel burst. Individual timed swipes blocked
    // the runtime for 160 ms each, accumulating seconds of delayed scrolling.
    const QPointF delta=!e->pixelDelta().isNull() ? QPointF(e->pixelDelta())
        : QPointF(e->angleDelta().x()/120.0*rect.width()*.09,e->angleDelta().y()/120.0*rect.height()*.09);
    if(!delta.isNull()) {
        // On an iPhone over AirPlay the wheel is a short swipe in the middle
        // of the screen, which never goes Home or opens Notification Center
        // by accident; its finger goes down near the pointer once the burst
        // is longer than a tap (flushWheel). Other sessions drag at once.
        if(pointerFollowsHover()){if(!m_wheelActive && m_wheelDelta.isNull())m_wheelPoint=scrollStart(e->position(),rect);}
        else if(!m_wheelActive){m_wheelPoint=e->position();m_wheelActive=true;touch(m_wheelPoint,"down");}
        m_wheelDelta+=delta;
        // Bound unsent movement as well as the existing coalesced touch queue.
        m_wheelDelta.setX(std::clamp(m_wheelDelta.x(),-rect.width()*.8,rect.width()*.8));
        m_wheelDelta.setY(std::clamp(m_wheelDelta.y(),-rect.height()*.8,rect.height()*.8));
        if(!m_wheelFrame.isActive())m_wheelFrame.start();
        m_wheelEnd.start();
    }
    if(e->phase()==Qt::ScrollEnd)finishWheel();
    e->accept();
}
void NativeView::flushWheel() {
    if(m_wheelDelta.isNull() || (!m_wheelActive && !pointerFollowsHover()))return;
    const auto rect=contentRect().adjusted(1,1,-1,-1);
    if(rect.isEmpty()){m_wheelDelta={};return;}
    if(!m_wheelActive) {
        // Not a drag yet: the scrolling so far would be a tap. It stays for
        // the next wheel event, or goes with the burst (finishWheel).
        if(std::abs(m_wheelDelta.x())+std::abs(m_wheelDelta.y())<rect.height()*ScrollSlop)return;
        m_wheelActive=true;touch(m_wheelPoint,"down");
    }
    const auto next=m_wheelPoint+m_wheelDelta;
    const QPointF bounded(std::clamp(next.x(),rect.left(),rect.right()),std::clamp(next.y(),rect.top(),rect.bottom()));
    if(bounded!=m_wheelPoint){m_wheelPoint=bounded;touch(m_wheelPoint,"move");}
    if(next!=bounded) {
        // Start another drag within the same scroll area when the finger reaches
        // an edge; no swipe sleeps, device reconnects or pending gesture backlog.
        touch(m_wheelPoint,"up");
        if(next.x()!=bounded.x())m_wheelPoint.setX(rect.center().x());
        if(next.y()!=bounded.y())m_wheelPoint.setY(rect.center().y());
        touch(m_wheelPoint,"down");
        // Consume the remaining distance immediately. Ending the burst here
        // must never leave a stationary down/up pair that clicks a control.
        const auto continued=m_wheelPoint+(next-bounded);
        m_wheelPoint={std::clamp(continued.x(),rect.left(),rect.right()),std::clamp(continued.y(),rect.top(),rect.bottom())};
        touch(m_wheelPoint,"move");
    }
    m_wheelDelta={};
}
void NativeView::finishWheel() {
    m_wheelFrame.stop();m_wheelEnd.stop();
    flushWheel();
    if(m_wheelActive)touch(m_wheelPoint,"up");
    m_wheelActive=false;m_wheelDelta={};
}
#include "nativeview.moc"
