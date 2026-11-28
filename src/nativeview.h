#pragma once
#include <QQuickItem>
#include <QImage>
#include <QThread>
#include <QLocalSocket>
#include <QQueue>
#include <QJsonObject>
#include <QTimer>
#include <QElapsedTimer>

class VideoDecoder;
class NativeView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QVariantMap session READ session WRITE setSession NOTIFY sessionChanged)
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY sourceSizeChanged)
    Q_PROPERTY(QRectF contentRect READ contentRect NOTIFY contentRectChanged)
    Q_PROPERTY(quint64 frameCount READ frameCount NOTIFY frameChanged)
    Q_PROPERTY(double framesPerSecond READ framesPerSecond NOTIFY statisticsChanged)
public:
    explicit NativeView(QQuickItem *parent=nullptr);
    ~NativeView() override;
    QVariantMap session() const {return m_session;}
    void setSession(const QVariantMap &session);
    QString state() const {return m_state;}
    QString error() const {return m_error;}
    QSize sourceSize() const {return m_image.size();}
    QRectF contentRect() const;
    quint64 frameCount() const {return m_frames;}
    double framesPerSecond() const {return m_fps;}
    Q_INVOKABLE void sendInput(QVariantMap arguments);
    Q_INVOKABLE void insertText(const QString &text);
    // Frame-edge presses use the same live pointer path as the picture.
    // Coordinates are local to this item; touch() clamps them to the screen.
    Q_INVOKABLE void beginTouch(const QPointF &point);
    Q_INVOKABLE void moveTouch(const QPointF &point);
    Q_INVOKABLE void endTouch(const QPointF &point);
    Q_INVOKABLE void cancelTouch();
    // The last decoded picture at full size, for streams the session cannot capture itself.
    Q_INVOKABLE bool saveFrame(const QString &path) const;
signals:
    void sessionChanged();
    void stateChanged();
    void frameChanged();
    void sourceSizeChanged();
    void contentRectChanged();
    void statisticsChanged();
    // `code` is the runtime's error code where it gave one, such as
    // bluetooth_not_paired, so the desktop can say what to do in its own words.
    void inputError(const QString &message,const QString &code=QString());
protected:
    QSGNode *updatePaintNode(QSGNode *,UpdatePaintNodeData *) override;
    void geometryChange(const QRectF &,const QRectF &) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseUngrabEvent() override;
    void hoverMoveEvent(QHoverEvent *) override;
    void hoverLeaveEvent(QHoverEvent *) override;
    bool pointerFollowsHover() const;
    void updatePointerCursor();
    void keyPressEvent(QKeyEvent *) override;
    void keyReleaseEvent(QKeyEvent *) override;
    void focusOutEvent(QFocusEvent *) override;
    void wheelEvent(QWheelEvent *) override;
private:
    void touch(const QPointF &,const QString &);
    // What the session's input_capabilities offer: a key name in its keys,
    // and whether it types physical keys (AirPlay's scancode).
    bool offersKey(const QString &) const;
    bool typesPhysicalKeys() const;
    void backSwipe();
    void flushWheel();
    void finishWheel();
    void nextInput();
    void finishInput();
    QThread m_thread;
    VideoDecoder *m_decoder;
    QVariantMap m_session;
    QString m_state="disconnected",m_error;
    QImage m_image;
    bool m_dirty=false,m_pressed=false,m_hasTouch=false;
    QPointF m_lastPoint,m_lastTarget;
    // How far the press in progress was moved to reach an edge, 0..1 of the
    // picture (AirPlay only, see edgeSnapped in nativeview.cpp).
    QPointF m_edgeShift;
    quint64 m_frames=0,m_previousFrames=0;
    quint64 m_generation=0;
    double m_fps=0;
    QQueue<QJsonObject> m_inputs;
    QLocalSocket m_control;
    QTimer m_inputTimeout,m_statistics,m_wheelFrame,m_wheelEnd;
    // A wheel burst: where its finger goes down, the scrolling not sent yet,
    // and whether the finger is down (on AirPlay only once the burst is
    // longer than a tap).
    QPointF m_wheelPoint,m_wheelDelta;
    bool m_wheelActive=false;
    // Stamps every AirPlay touch, so the runtime knows how long the pointer rested.
    QElapsedTimer m_clock;
    // Whether AltGr (right Alt) is held: Qt's modifier flags do not tell it from left Alt.
    bool m_altGr=false;
    QByteArray m_response;
};
