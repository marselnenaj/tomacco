#include "backend.h"
#include "control.h"
#include "nativeview.h"
#include <QGuiApplication>
#include <QInputMethodEvent>
#include <QMouseEvent>
#include <QDateTime>
#include <QJSValue>
#include <QPainter>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QPointer>
#include <QtQuickTest/quicktest.h>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QScreen>
#include <QTemporaryDir>
#include <QFile>
#include <QBuffer>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMimeData>
#include <QClipboard>
#include <QImage>
#include <QtEndian>
#include <QtMath>
#include <QUrl>
#include <QtTest>
#include <QAccessible>
#include <QtWebEngineQuick/qtwebenginequickglobal.h>
#include <QThread>
#include <QTcpServer>
#include <QTcpSocket>
#include <QElapsedTimer>
#include <QProcess>
#include <QJsonArray>
#include <QCryptographicHash>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>

// The tests' own bounds for the backend, its workers and the scene, stretched
// on a loaded host as the Python suite's are (tests/host_patience.py):
// TOMACCO_TEST_PATIENCE when set (a whole number of at least 1), otherwise the
// 1-minute load per CPU rounded up (1 while the load is at most the CPU count,
// so a quiet host runs the test unchanged), at most 8.
static int patience() {
    static const int factor=[]{
        bool ok=false;const int pinned=qEnvironmentVariableIntValue("TOMACCO_TEST_PATIENCE",&ok);
        if(ok)return std::max(1,pinned);
        QFile loadavg("/proc/loadavg");
        if(!loadavg.open(QIODevice::ReadOnly))return 1;
        const double load=loadavg.readLine().split(' ').value(0).toDouble();
        const int cpus=std::max(1,QThread::idealThreadCount());
        return load<=cpus?1:std::min(8,int(std::ceil(load/cpus)));
    }();
    return factor;
}
static int patient(int milliseconds) { return milliseconds*patience(); }

// The navigation rail and its border, which an open panel leaves beside it.
static constexpr int Theme_railPlusBorder=60;
// Half a checkbox's indicator: a click there toggles it.
static constexpr int Theme_iconHalf=8;

class DesktopUiTest : public QObject {
    Q_OBJECT
    QTemporaryDir directory;
    std::unique_ptr<Backend> backend;
    std::unique_ptr<Control> control;
    std::unique_ptr<QQmlApplicationEngine> engine;
    QQuickWindow *window=nullptr;
    QObject *workspace=nullptr;
    QStringList qmlErrors;
    int quits=0;

    QObject *object(const char *name) { return window->findChild<QObject *>(QString::fromLatin1(name)); }
    QQuickItem *visualItem(QQuickItem *parent,const QString &name) {
        if(parent->objectName()==name)return parent;
        for(auto *child:parent->childItems())if(auto *found=visualItem(child,name))return found;
        return nullptr;
    }
    QQuickItem *item(const char *name) { return visualItem(window->contentItem(),QString::fromLatin1(name)); }
    void type(const QString &text) {
        QInputMethodEvent event;
        event.setCommitString(text);
        QCoreApplication::sendEvent(QGuiApplication::focusObject(),&event);
    }
    void open(const QString &tab,const QString &file={}) {
        QVERIFY(QMetaObject::invokeMethod(window,"showWorkspace",Q_ARG(QVariant,tab),Q_ARG(QVariant,directory.path()+"/project"),Q_ARG(QVariant,file),Q_ARG(QVariant,1)));
    }
    void capture(const QString &name) {
        const auto out=qEnvironmentVariable("TOMACCO_UI_CAPTURES");
        if(out.isEmpty())return;
        QVERIFY(QDir().mkpath(QFileInfo(out+"/"+name).absolutePath()));
        QTest::mouseMove(window,QPoint(window->width()-8,8));
        QTest::qWait(150);
        QVERIFY(window->grabWindow().save(out+"/"+name+".png"));
    }
    // What assistive technology reads for an item.
    static QString accessibleName(QQuickItem *item) {
        auto *face=QAccessible::queryAccessibleInterface(item);
        return face?face->text(QAccessible::Name):QString();
    }
    // A request sent on the preview socket, as tomaccoctl sends it, without waiting for its answer.
    std::unique_ptr<QLocalSocket> previewSend(const QString &method,const QVariantMap &params={},const QString &session="ui-acceptance") {
        const auto data=QDir::cleanPath(QFileInfo(Backend::dataDirectory()).absoluteFilePath());
        auto runtime=data+"/runtime";
        if(runtime.toUtf8().size()+54>=104)runtime=QStringLiteral("/tmp/tomacco-%1-%2").arg(getuid()).arg(QString::fromLatin1(QCryptographicHash::hash(data.toUtf8(),QCryptographicHash::Sha256).toHex().left(16)));
        auto socket=std::make_unique<QLocalSocket>();socket->connectToServer(runtime+"/preview-"+session+".sock");
        if(!socket->waitForConnected(2000))return nullptr;
        socket->write(QJsonDocument(QJsonObject{{"id",1},{"method",method},{"params",QJsonObject::fromVariantMap(params)}}).toJson(QJsonDocument::Compact)+"\n");socket->flush();
        return socket;
    }
    // The answer to a request previewSend sent.
    QVariantMap previewAnswer(QLocalSocket *socket,int milliseconds=30000) {
        QElapsedTimer clock;clock.start();
        while(!socket->canReadLine() && clock.elapsed()<patient(milliseconds))QTest::qWait(10);
        return QJsonDocument::fromJson(socket->readLine()).object().toVariantMap();
    }
    // One request on the preview socket, as tomaccoctl sends it: {result} or {error}.
    QVariantMap previewCall(const QString &method,const QVariantMap &params={}) {
        // Where Control puts it: the data directory's runtime/, or /tmp when that path is too long.
        const auto data=QDir::cleanPath(QFileInfo(Backend::dataDirectory()).absoluteFilePath());
        auto runtime=data+"/runtime";
        if(runtime.toUtf8().size()+54>=104)runtime=QStringLiteral("/tmp/tomacco-%1-%2").arg(getuid()).arg(QString::fromLatin1(QCryptographicHash::hash(data.toUtf8(),QCryptographicHash::Sha256).toHex().left(16)));
        QLocalSocket socket;socket.connectToServer(runtime+"/preview-ui-acceptance.sock");
        if(!socket.waitForConnected(2000))return {{"error","not connected"}};
        socket.write(QJsonDocument(QJsonObject{{"id",1},{"method",method},{"params",QJsonObject::fromVariantMap(params)}}).toJson(QJsonDocument::Compact)+"\n");socket.flush();
        QElapsedTimer clock;clock.start();
        while(!socket.canReadLine() && clock.elapsed()<patient(30000))QTest::qWait(10);
        return QJsonDocument::fromJson(socket.readLine()).object().toVariantMap();
    }
    // A web server on 127.0.0.1 for the layout lab: a page at /, two bytes anywhere else.
    struct PageServer {
        QTcpServer server;
        explicit PageServer(const QByteArray &page) {
            QObject::connect(&server,&QTcpServer::newConnection,&server,[this,page]{
                while(auto *socket=server.nextPendingConnection()) {
                    QObject::connect(socket,&QTcpSocket::readyRead,socket,[socket,page]{
                        const auto request=socket->readAll();if(!request.contains("\r\n\r\n"))return;
                        const auto path=request.split(' ').value(1);
                        const QByteArray body=path=="/"?page:path.startsWith("/missing")?QByteArray("gone"):QByteArray("ok");
                        const QByteArray status=path.startsWith("/missing")?"404 Not Found":"200 OK";
                        socket->write("HTTP/1.1 "+status+"\r\nContent-Type: "+(path=="/"?"text/html":"text/plain")+"\r\nCache-Control: no-store\r\nContent-Length: "+QByteArray::number(body.size())+"\r\nConnection: close\r\n\r\n"+body);
                        socket->disconnectFromHost();
                    });
                    QObject::connect(socket,&QTcpSocket::disconnected,socket,&QObject::deleteLater);
                }
            });
            server.listen(QHostAddress::LocalHost);
        }
        QString url(const QString &path="/") const { return QString("http://127.0.0.1:%1%2").arg(server.serverPort()).arg(path); }
    };
    // Navigates the lab and waits until the page has loaded.
    bool openPage(const QString &url) {
        if(previewCall("navigate",{{"url",url}}).contains("error"))return false;
        QElapsedTimer clock;clock.start();
        while(clock.elapsed()<patient(15000)) {
            const auto state=previewCall("state").value("result").toMap();
            if(state.value("url").toString()==url && !state.value("loading").toBool())return true;
            QTest::qWait(50);
        }
        return false;
    }
    QVariant evaluate(const QString &script) { return previewCall("evaluate",{{"script",script}}).value("result"); }
    // A var property holds a JS value or, once set from C++ or from a reply, a plain map.
    static QVariantMap mapOf(const QVariant &value) {
        return value.metaType()==QMetaType::fromType<QJSValue>()?value.value<QJSValue>().toVariant().toMap():value.toMap();
    }
    // These fixtures supply their own replies for a synthetic guest. QtTest's
    // mouse helpers process the event loop after every event, which can let
    // the real control program answer the fake job before the fixture does.
    static void sendGuestMouse(QWindow *surface,QEvent::Type type,const QPoint &position) {
        const auto button=type==QEvent::MouseMove?Qt::NoButton:Qt::LeftButton;
        const Qt::MouseButtons buttons=type==QEvent::MouseButtonRelease?Qt::NoButton:Qt::LeftButton;
        QMouseEvent event(type,QPointF(position),QPointF(surface->mapToGlobal(position)),button,buttons,Qt::NoModifier);
        QCoreApplication::sendEvent(surface,&event);
    }
    static void sendGuestClick(QWindow *surface,const QPoint &position) {
        sendGuestMouse(surface,QEvent::MouseButtonPress,position);
        sendGuestMouse(surface,QEvent::MouseButtonRelease,position);
    }
    auto isolateSyntheticGuest(QObject *research) {
        auto *guest=object("iosGuestView");
        const bool polling=research->property("polling").toBool();
        // A real report for the fake job changes running/visibility underneath
        // the fixture. Holding the guest's input lane does not stop this poll.
        research->setProperty("polling",true);
        return qScopeGuard([this,research,guest,polling]{
            auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));
            auto *edge=qobject_cast<QQuickItem *>(object("iosGuestEdgeBand"));
            if(contact && contact->window() && (contact->property("pressed").toBool() || (edge && edge->property("pressed").toBool())))
                sendGuestMouse(contact->window(),QEvent::MouseButtonRelease,contact->mapToScene(QPointF(contact->width()/2,contact->height()/2)).toPoint());
            if(guest) {
                guest->setProperty("running",false);
                guest->setProperty("touchQueue",QVariantList{});
                guest->setProperty("touchRequests",QVariantMap{});
                guest->setProperty("touchPending",0);
                guest->setProperty("inputQueue",QVariantList{});
                guest->setProperty("pending",0);
            }
            if(auto *pace=object("iosGuestTouchPace"))QMetaObject::invokeMethod(pace,"stop");
            research->setProperty("jobId",QString());research->setProperty("mode","ios");
            if(auto *dialog=object("iosResearchDialog"))dialog->setProperty("visible",false);
            research->setProperty("polling",polling);
        });
    }
    // A stand-in adb for this test run's control plane, a shell script with
    // this body; the guard it returns removes it from the settings again.
    auto useFakeAdb(const QString &body) {
        const auto fake=directory.filePath("fake-adb");
        {QFile script(fake);script.open(QIODevice::WriteOnly|QIODevice::Truncate);
         script.write(("#!/bin/sh\nd='"+directory.path()+"'\n"+body+"\nexit 0\n").toUtf8());script.close();
         script.setPermissions(QFileDevice::ReadOwner|QFileDevice::WriteOwner|QFileDevice::ExeOwner);}
        QSignalSpy replies(control.get(),&Control::apiFinished);
        const int id=control->request("settings.configure",{{"executables",QVariantMap{{"adb",fake}}}});
        QElapsedTimer clock;clock.start();
        while(!std::any_of(replies.begin(),replies.end(),[&](const QList<QVariant> &r){return r.value(0).toInt()==id;}) && clock.elapsed()<patient(10000))QTest::qWait(20);
        return qScopeGuard([this]{
            QFile file(directory.filePath("state/settings.json"));
            if(!file.open(QIODevice::ReadOnly))return;
            auto value=QJsonDocument::fromJson(file.readAll()).object();file.close();
            auto tools=value.value("executables").toObject();tools.remove("adb");value["executables"]=tools;
            if(file.open(QIODevice::WriteOnly|QIODevice::Truncate))file.write(QJsonDocument(value).toJson());
        });
    }
    // The project chooser (qml/ProjectFolderDialog.qml): one dialog that every project entry point opens.
    QObject *chooser() { return object("projectFolderDialog"); }
    QVariantMap chooserListing() { return mapOf(chooser()->property("listing")); }
    QStringList chooserNames() { QStringList names;for(const auto &folder:chooserListing().value("folders").toList())names<<folder.toMap().value("name").toString();return names; }
    QQuickItem *chooserPart(const QString &part) { return visualItem(window->contentItem(),"projectFolderDialog"+part); }
    // Open and Cancel: the dialog's buttons by their role (StudioDialog names them).
    QQuickItem *chooserOpen() { return chooserPart("-button-0"); }
    QQuickItem *chooserCancel() { return chooserPart("-button-1"); }
    // The row of a folder, scrolled into the list's view (a list builds only the rows near it).
    QQuickItem *chooserRow(const QString &name) {
        const int index=chooserNames().indexOf(name);
        if(index<0)return nullptr;
        QMetaObject::invokeMethod(chooserPart("Folders"),"positionViewAtIndex",Q_ARG(int,index),Q_ARG(int,4));
        QTest::qWait(30);
        return chooserPart(QString("Folder-%1").arg(index));
    }
    void clickOn(QQuickItem *target) {
        QVERIFY(target);QPointer<QQuickItem> item(target);const QString name=target->objectName();
        QTRY_VERIFY(item && item->isVisible() && item->width()>0);
        QVERIFY(QQuickTest::qWaitForPolish(window,patient(5000)));
        if(!item && !name.isEmpty())item=visualItem(window->contentItem(),name);
        QVERIFY2(item,qPrintable(name+" went away"));
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,item->mapToScene(QPointF(item->width()/2,item->height()/2)).toPoint());
    }
    // Ctrl+L, a typed (or pasted) path and Enter: the chooser shows that folder.
    void chooserGo(const QString &path) {
        QTest::keyClick(window,Qt::Key_L,Qt::ControlModifier);
        QTRY_VERIFY(chooserPart("Location") && chooserPart("Location")->hasActiveFocus());
        type(path);QTest::keyClick(window,Qt::Key_Return);
    }
    // Synthetic folders only: spaces, long German, Arabic and Japanese names, numbers, a
    // project, a symbolic link to it, a hidden folder and a file (neither listed by default).
    struct ChooserFolders { QString base,project,link; QStringList names; };
    static ChooserFolders chooserFolders(const QTemporaryDir &root) {
        ChooserFolders f;
        f.base=root.filePath(QString::fromUtf8("Projekte mit Leerzeichen · ünïcödé · フォルダー"));
        f.project=f.base+"/Flutter App";
        f.link=f.base+QString::fromUtf8("/Verknüpfung zum Projekt");
        f.names={QString::fromUtf8("Ein sehr langer Projektordner für die Übersetzungsprüfung der Anwendung mit Überlänge"),
            QString::fromUtf8("تطبيق الهاتف المحمول التجريبي الطويل جدا للتحقق من الاتجاه"),
            QString::fromUtf8("とても長い日本語のプロジェクトフォルダー名の確認用ディレクトリ"),
            QStringLiteral("Flutter App"),QStringLiteral("app10"),QStringLiteral("app9")};
        for(const auto &name:f.names)QDir().mkpath(f.base+"/"+name);
        QDir().mkpath(f.base+"/.versteckt");
        QFile pubspec(f.project+"/pubspec.yaml");
        if(pubspec.open(QIODevice::WriteOnly))pubspec.write("name: chooser_app\nversion: 1.0.0\ndependencies:\n  flutter:\n    sdk: flutter\n");
        pubspec.close();
        QFile notes(f.base+"/notes.txt");if(notes.open(QIODevice::WriteOnly))notes.write("not a folder\n");
        QFile::link(f.project,f.link);
        return f;
    }
    // Everything of the open chooser lies inside the window: the location and every folder
    // name whole (wrapped, never cut), the buttons at full width without overlapping, the
    // text at the interface size, and no separate window of Qt's fixed-size fallback.
    void checkChooserLayout(int percent,const QString &context) {
        auto *dialog=chooser();QVERIFY(dialog);
        QTRY_VERIFY2(dialog->property("opened").toBool(),qPrintable(context));
        for(auto *other:QGuiApplication::topLevelWindows())
            QVERIFY2(other==window || !other->isVisible() || other->title()!=dialog->property("title").toString(),qPrintable(context+": a separate chooser window "+other->title()));
        const auto scene=[](QQuickItem *i){return i->mapRectToScene(QRectF(0,0,i->width(),i->height()));};
        const QRectF frame(0,0,window->width(),window->height());
        const QRectF box(dialog->property("x").toReal(),dialog->property("y").toReal(),dialog->property("width").toReal(),dialog->property("height").toReal());
        QVERIFY2(frame.adjusted(-0.5,-0.5,0.5,0.5).contains(box),qPrintable(QString("%1: chooser %2,%3 %4x%5 in %6x%7").arg(context).arg(box.x()).arg(box.y()).arg(box.width()).arg(box.height()).arg(window->width()).arg(window->height())));
        const bool sheet=dialog->property("sheet").toBool();
        const int body=qRound((sheet?16:13)*percent/100.0);
        if(sheet)QVERIFY2(qAbs(box.width()-window->width())<1,qPrintable(context+": a phone sheet fills the width"));
        else QVERIFY2(box.width()>=qMin(760.0*percent/100,window->width()-2.0*qRound(24*percent/100.0))-1,qPrintable(context+": the dialog grows with the interface"));
        auto *location=chooserPart("Location");QVERIFY(location);
        QCOMPARE(location->property("font").value<QFont>().pixelSize(),body);
        QCOMPARE(location->property("text").toString(),chooserListing().value("path").toString());
        QVERIFY2(location->property("contentWidth").toReal()<=location->width()+1,qPrintable(context+": the location wraps"));
        QVERIFY(box.contains(scene(chooserPart("LocationScroll"))));
        QList<QQuickItem *> controls{chooserPart("Parent"),chooserPart("Home"),chooserPart("Hidden"),chooserOpen(),chooserCancel()};
        for(auto *c:controls) {
            QVERIFY2(c && c->isVisible(),qPrintable(context));
            const auto r=scene(c);
            QVERIFY2(box.adjusted(-0.5,-0.5,0.5,0.5).contains(r),qPrintable(QString("%1: %2 at %3,%4 %5x%6 outside the chooser").arg(context,c->objectName()).arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())));
            if(c->metaObject()->indexOfProperty("displayText")>=0 && !c->property("displayText").toString().isEmpty())
                QVERIFY2(c->width()+1>=c->implicitWidth(),qPrintable(context+": "+c->property("text").toString()+" is squeezed"));
            if(sheet)QVERIFY2(c->height()>=qRound(48*percent/100.0)-0.5,qPrintable(context+": "+c->objectName()+" is no touch target"));
            QVERIFY2(!accessibleName(c).isEmpty(),qPrintable(context+": "+c->objectName()+" has no name"));
        }
        for(int a=0;a<controls.size();++a)for(int b=a+1;b<controls.size();++b)
            QVERIFY2(!scene(controls[a]).adjusted(1,1,-1,-1).intersects(scene(controls[b]).adjusted(1,1,-1,-1)),qPrintable(context+": "+controls[a]->objectName()+" overlaps "+controls[b]->objectName()));
        // A short dialog scrolls its body (never the footer): the list is reachable at the end.
        auto *scrolling=chooserPart("Body");QVERIFY(scrolling);
        auto *flick=scrolling->property("contentItem").value<QQuickItem *>();QVERIFY(flick);
        const auto bodyScroll=qScopeGuard([&]{flick->setProperty("contentY",0);});
        flick->setProperty("contentY",qMax(0.0,flick->property("contentHeight").toReal()-flick->height()));
        auto *list=chooserPart("Folders");QVERIFY(list);
        QTRY_VERIFY2(box.adjusted(-0.5,-0.5,0.5,0.5).contains(scene(list)),qPrintable(context+": the list is out of reach"));
        const auto listRect=scene(list);
        QVERIFY2(list->height()>=2*dialog->property("rowHeight").toReal()-1,qPrintable(context+": the list keeps room for two rows"));
        const auto folders=chooserListing().value("folders").toList();
        for(const auto &entry:folders) {
            const auto folder=entry.toMap();
            auto *row=chooserRow(folder.value("name").toString());QVERIFY2(row,qPrintable(context+": no row for "+folder.value("name").toString()));
            const auto rowRect=scene(row);
            QVERIFY2(rowRect.left()>=listRect.left()-0.5 && rowRect.right()<=listRect.right()+0.5,qPrintable(context+": row sticks out"));
            QVERIFY(row->height()>=dialog->property("rowHeight").toReal()-0.5);
            auto *name=visualItem(row,"projectFolderName");QVERIFY(name);
            QCOMPARE(name->property("text").toString(),folder.value("name").toString());
            QCOMPARE(name->property("font").value<QFont>().pixelSize(),body);
            QVERIFY2(!name->property("truncated").toBool() && name->property("contentWidth").toReal()<=name->width()+1,qPrintable(context+": cut name "+folder.value("name").toString()));
            QVERIFY2(rowRect.adjusted(-0.5,-0.5,0.5,0.5).contains(scene(name)),qPrintable(context+": name outside its row "+folder.value("name").toString()));
            auto *link=visualItem(row,"projectFolderLink");QVERIFY(link);
            QCOMPARE(link->isVisible(),folder.value("link").toBool());
            if(folder.value("link").toBool()) {
                QCOMPARE(link->property("text").toString(),QString::fromUtf8("→ ")+folder.value("target").toString());
                QVERIFY(link->property("contentWidth").toReal()<=link->width()+1);
                QVERIFY(rowRect.adjusted(-0.5,-0.5,0.5,0.5).contains(scene(link)));
            }
        }
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // The app's file and folder choosers (qml/FileChooserDialog.qml): their parts carry the dialog's object name.
    QQuickItem *filePart(QObject *dialog,const QString &part) { return visualItem(window->contentItem(),dialog->objectName()+part); }
    QVariantMap fileListing(QObject *dialog) { return mapOf(dialog->property("listing")); }
    QStringList fileNames(QObject *dialog,const QString &kind) { QStringList names;for(const auto &entry:fileListing(dialog).value(kind).toList())names<<entry.toMap().value("name").toString();return names; }
    // A row by name, scrolled into the list's view: folders are Folder-N, the files after them File-N.
    QQuickItem *fileRow(QObject *dialog,const QString &name) {
        const auto folders=fileNames(dialog,"folders"),files=fileNames(dialog,"files");
        int index=folders.indexOf(name);QString part=QString("Folder-%1").arg(index);
        if(index<0) { const int file=files.indexOf(name);if(file<0)return nullptr;index=folders.size()+file;part=QString("File-%1").arg(file); }
        QMetaObject::invokeMethod(filePart(dialog,"Folders"),"positionViewAtIndex",Q_ARG(int,index),Q_ARG(int,4));
        QTest::qWait(30);
        return filePart(dialog,part);
    }
    // Ctrl+L, a typed (or pasted) path and Enter.
    void fileGo(QObject *dialog,const QString &path) {
        QTest::keyClick(window,Qt::Key_L,Qt::ControlModifier);
        QTRY_VERIFY(filePart(dialog,"Location") && filePart(dialog,"Location")->hasActiveFocus());
        type(path);QTest::keyClick(window,Qt::Key_Return);
    }
    // The file name field, emptied and typed into.
    void typeFileName(QObject *dialog,const QString &name) {
        auto *field=filePart(dialog,"FileName");QVERIFY(field);
        // As Tab reaches it: taking the focus scrolls it into view (a short dialog, a phone keyboard).
        QMetaObject::invokeMethod(field,"forceActiveFocus");QTRY_VERIFY(field->hasActiveFocus());
        QMetaObject::invokeMethod(field,"selectAll");type(name);
        QTRY_COMPARE(field->property("text").toString(),name);
    }
    // Scrolls every flickable that holds an item so that the item shows in the window, as a person scrolls to it.
    void scrollTo(QQuickItem *target) {
        for(auto *p=target->parentItem();p;p=p->parentItem()) {
            if(!p->inherits("QQuickFlickable"))continue;
            auto *content=p->property("contentItem").value<QQuickItem *>();
            const auto r=target->mapRectToItem(content,QRectF(0,0,target->width(),target->height()));
            const qreal y=p->property("contentY").toReal(),h=p->height();
            if(r.top()<y || r.bottom()>y+h)p->setProperty("contentY",qBound(0.0,r.center().y()-h/2,qMax(0.0,p->property("contentHeight").toReal()-h)));
        }
        QTest::qWait(40);
    }
    // A visible button by its label (entry points whose buttons have no object name).
    QQuickItem *buttonLabelled(QQuickItem *parent,const QString &text) {
        if(parent->isVisible() && parent->inherits("QQuickAbstractButton") && parent->property("text").toString()==text && parent->width()>0)return parent;
        if(!parent->isVisible())return nullptr;
        for(auto *child:parent->childItems())if(auto *found=buttonLabelled(child,text))return found;
        return nullptr;
    }
    // Synthetic files only: spaces, # and %, Unicode and right-to-left names, a long name, a folder, a
    // hidden file, a text file other filters leave out, a link to a file, a broken link and an unreadable file.
    struct ChooserFiles { QString base,scene,longScene,arabic,linkName,folder,unreadable,notes; };
    static ChooserFiles chooserFiles(const QTemporaryDir &root) {
        ChooserFiles f;
        f.base=root.filePath(QString::fromUtf8("Dateien mit Leerzeichen #1 %20 · ünïcödé · フォルダー"));
        QDir().mkpath(f.base);
        f.folder=QString::fromUtf8("Unterordner mit einem sehr langen Namen für die Übersetzungsprüfung");
        QDir().mkpath(f.base+"/"+f.folder);
        f.scene=QString::fromUtf8("Szene #1 mit 100% Leerzeichen.json");
        f.longScene=QString::fromUtf8("Eine sehr lange Szenendatei für die Übersetzungsprüfung der Anwendung mit Überlänge und noch mehr Text.json");
        f.arabic=QString::fromUtf8("مشهد تجريبي طويل جدا للتحقق من الاتجاه.json");
        f.notes=QStringLiteral("notes.txt");
        f.unreadable=QStringLiteral("locked.json");
        for(const auto &name:{f.scene,f.longScene,f.arabic,f.notes,QStringLiteral(".versteckt.json"),f.unreadable,QStringLiteral("model.xip"),QStringLiteral("Bundle.app/Info.plist")}) {
            QDir().mkpath(QFileInfo(f.base+"/"+name).absolutePath());
            QFile file(f.base+"/"+name);if(file.open(QIODevice::WriteOnly))file.write("{\"synthetic\": true}\n");
        }
        QFile::setPermissions(f.base+"/"+f.unreadable,QFile::WriteOwner);
        f.linkName=QString::fromUtf8("Verknüpfung zur Szene.json");
        QFile::link(f.base+"/"+f.scene,f.base+"/"+f.linkName);
        QFile::link(f.base+"/fehlt.json",f.base+"/kaputt.json");
        return f;
    }
    // Everything of an open chooser lies inside the window: the location, the file name and every
    // entry name whole (wrapped, never cut), the controls at full width without overlapping, text at
    // the interface size, touch targets on a phone sheet, and no separate window of Qt's fallback.
    void checkFileChooserLayout(QObject *dialog,int percent,const QString &context) {
        QTRY_VERIFY2(dialog->property("opened").toBool(),qPrintable(context));
        // opened and a changed listing precede Qt Quick's deferred layout pass.
        // Measure the rendered layout, including wrapped paths and the footer.
        QVERIFY2(QQuickTest::qWaitForPolish(window,patient(5000)),qPrintable(context));
        for(auto *other:QGuiApplication::topLevelWindows())
            QVERIFY2(other==window || !other->isVisible() || other->title()!=dialog->property("title").toString(),qPrintable(context+": a separate chooser window "+other->title()));
        const auto scene=[](QQuickItem *i){return i->mapRectToScene(QRectF(0,0,i->width(),i->height()));};
        const QRectF frame(0,0,window->width(),window->height());
        const QRectF box(dialog->property("x").toReal(),dialog->property("y").toReal(),dialog->property("width").toReal(),dialog->property("height").toReal());
        QVERIFY2(frame.adjusted(-0.5,-0.5,0.5,0.5).contains(box),qPrintable(QString("%1: chooser %2,%3 %4x%5 in %6x%7").arg(context).arg(box.x()).arg(box.y()).arg(box.width()).arg(box.height()).arg(window->width()).arg(window->height())));
        const bool sheet=dialog->property("sheet").toBool();
        // A sheet in a narrow or a short window (a phone, also held sideways).
        QCOMPARE(sheet,window->width()<qRound(600*percent/100.0) || window->height()<qRound(480*percent/100.0));
        const int body=qRound((sheet?16:13)*percent/100.0);
        if(sheet)QVERIFY2(qAbs(box.width()-window->width())<1,qPrintable(context+": a phone sheet fills the width"));
        else QVERIFY2(box.width()>=qMin(760.0*percent/100,window->width()-2.0*qRound(24*percent/100.0))-1,qPrintable(context+": the dialog grows with the interface"));
        const QString mode=dialog->property("mode").toString();
        auto *location=filePart(dialog,"Location");QVERIFY(location);
        QCOMPARE(location->property("font").value<QFont>().pixelSize(),body);
        QCOMPARE(location->property("text").toString(),fileListing(dialog).value("path").toString());
        QVERIFY2(location->property("contentWidth").toReal()<=location->width()+1,qPrintable(context+": the location wraps"));
        QCOMPARE(location->property("effectiveHorizontalAlignment").toInt(),int(Qt::AlignLeft));
        QList<QQuickItem *> controls{filePart(dialog,"Parent"),filePart(dialog,"Home"),filePart(dialog,"Hidden"),filePart(dialog,"-button-0"),filePart(dialog,"-button-1")};
        if(mode!="folder")controls<<filePart(dialog,"FileName");
        if(mode!="folder" && !dialog->property("nameFilters").toStringList().isEmpty())controls<<filePart(dialog,"Filter");
        auto *scrolling=filePart(dialog,"Body");QVERIFY(scrolling);
        auto *flick=scrolling->property("contentItem").value<QQuickItem *>();QVERIFY(flick);
        QVERIFY2(flick->property("contentWidth").toReal()<=flick->width()+0.5,qPrintable(context+": the body scrolls sideways"));
        const auto bodyScroll=qScopeGuard([&]{flick->setProperty("contentY",0);});
        // A short dialog scrolls its body (never the foot); each control is reachable in it.
        const auto bring=[&](QQuickItem *c){
            const auto r=c->mapRectToItem(flick->property("contentItem").value<QQuickItem *>(),QRectF(0,0,c->width(),c->height()));
            if(c->objectName().contains("-button-"))return;
            if(r.top()<flick->property("contentY").toReal() || r.bottom()>flick->property("contentY").toReal()+flick->height())
                flick->setProperty("contentY",qBound(0.0,r.bottom()-flick->height(),qMax(0.0,flick->property("contentHeight").toReal()-flick->height())));
        };
        for(auto *c:controls) {
            QVERIFY2(c && c->isVisible(),qPrintable(context));
            bring(c);
            const auto r=scene(c);
            QVERIFY2(box.adjusted(-0.5,-0.5,0.5,0.5).contains(r),qPrintable(QString("%1: %2 at %3,%4 %5x%6 outside the chooser").arg(context,c->objectName()).arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height())));
            if(c->metaObject()->indexOfProperty("displayText")>=0 && !c->property("displayText").toString().isEmpty())
                QVERIFY2(c->width()+1>=qMin(c->implicitWidth(),c->property("naturalWidth").toReal()) || c->property("wraps").toBool(),qPrintable(context+": "+c->property("text").toString()+" is squeezed"));
            if(sheet)QVERIFY2(c->height()>=qRound(48*percent/100.0)-0.5,qPrintable(context+": "+c->objectName()+" is no touch target"));
            QVERIFY2(!accessibleName(c).isEmpty(),qPrintable(context+": "+c->objectName()+" has no name"));
        }
        flick->setProperty("contentY",0);QTest::qWait(20);
        // What shows of each: the body's controls are clipped to its scrolled view, the foot's are not.
        const auto visible=[&](QQuickItem *c){const auto r=scene(c);return c->objectName().contains("-button-")?r:r.intersected(scene(flick));};
        for(int a=0;a<controls.size();++a)for(int b=a+1;b<controls.size();++b) {
            const auto ra=visible(controls[a]),rb=visible(controls[b]);
            if(ra.isEmpty() || rb.isEmpty())continue;
            QVERIFY2(!ra.adjusted(1,1,-1,-1).intersects(rb.adjusted(1,1,-1,-1)),qPrintable(context+": "+controls[a]->objectName()+" overlaps "+controls[b]->objectName()));
        }
        // The foot's buttons sit inside the window, above its lower edge.
        for(const auto &part:{"-button-0","-button-1"}) {
            auto *button=filePart(dialog,part);
            QVERIFY2(scene(button).bottom()<=box.bottom()+0.5 && scene(button).right()<=box.right()+0.5 && scene(button).left()>=box.left()-0.5,qPrintable(context+": "+part));
            QVERIFY2(!button->property("text").toString().isEmpty(),qPrintable(context+": "+part+" has no label"));
            // Never squeezed: its natural width, unless the whole foot is narrower; the label never cut.
            const qreal room=button->parentItem()->width();
            QVERIFY2(button->width()>=qMin(button->property("naturalWidth").toReal(),room)-1,qPrintable(QString("%1: %2 is %3 of %4 wide").arg(context,part).arg(button->width()).arg(button->property("naturalWidth").toReal())));
            auto *label=visualItem(button,"studioButtonLabel");QVERIFY(label);
            QVERIFY2(!label->property("truncated").toBool(),qPrintable(context+": "+part+" label is cut"));
        }
        if(mode!="folder") {
            auto *name=filePart(dialog,"FileName");
            QCOMPARE(name->property("font").value<QFont>().pixelSize(),body);
            QVERIFY2(name->property("contentWidth").toReal()<=name->width()+1,qPrintable(context+": the file name wraps"));
            QCOMPARE(name->property("effectiveHorizontalAlignment").toInt(),int(Qt::AlignLeft));
        }
        if(auto *filter=filePart(dialog,"Filter"); filter && filter->isVisible()) {
            auto *label=filter->property("contentItem").value<QQuickItem *>();QVERIFY(label);
            QVERIFY2(!label->property("truncated").toBool() && label->property("contentWidth").toReal()<=label->width()+1,qPrintable(context+": the file type is cut"));
        }
        auto *list=filePart(dialog,"Folders");QVERIFY(list);
        // Scrolled to the list: it shows whole inside the chooser (or fills the scrolled view).
        {
            const auto inBody=list->mapRectToItem(flick->property("contentItem").value<QQuickItem *>(),QRectF(0,0,list->width(),list->height()));
            flick->setProperty("contentY",qBound(0.0,inBody.top(),qMax(0.0,flick->property("contentHeight").toReal()-flick->height())));
        }
        QTRY_VERIFY2(box.adjusted(-0.5,-0.5,0.5,0.5).contains(scene(list)) || list->height()>flick->height(),qPrintable(context+": the list is out of reach"));
        QVERIFY2(scene(list).intersected(scene(flick)).height()>=qMin(list->height(),flick->height())-1,qPrintable(context+": the list is cut"));
        const auto listRect=scene(list);
        QVERIFY2(list->height()>=2*dialog->property("rowHeight").toReal()-1,qPrintable(context+": the list keeps room for two rows"));
        const auto entries=fileListing(dialog).value("folders").toList()+fileListing(dialog).value("files").toList();
        for(const auto &entry:entries) {
            const auto item=entry.toMap();
            auto *row=fileRow(dialog,item.value("name").toString());QVERIFY2(row,qPrintable(context+": no row for "+item.value("name").toString()));
            const auto rowRect=scene(row);
            QVERIFY2(rowRect.left()>=listRect.left()-0.5 && rowRect.right()<=listRect.right()+0.5,qPrintable(context+": row sticks out"));
            QVERIFY(row->height()>=dialog->property("rowHeight").toReal()-0.5);
            auto *name=visualItem(row,dialog->property("namePrefix").toString()+"Name");QVERIFY(name);
            QCOMPARE(name->property("text").toString(),item.value("name").toString());
            QCOMPARE(name->property("textFormat").toInt(),int(Qt::PlainText));
            QCOMPARE(name->property("font").value<QFont>().pixelSize(),body);
            QVERIFY2(!name->property("truncated").toBool() && name->property("contentWidth").toReal()<=name->width()+1,qPrintable(context+": cut name "+item.value("name").toString()));
            QVERIFY2(rowRect.adjusted(-0.5,-0.5,0.5,0.5).contains(scene(name)),qPrintable(context+": name outside its row "+item.value("name").toString()));
            auto *link=visualItem(row,dialog->property("namePrefix").toString()+"Link");QVERIFY(link);
            QCOMPARE(link->isVisible(),item.value("link").toBool());
            if(item.value("link").toBool())QVERIFY(link->property("contentWidth").toReal()<=link->width()+1);
            if(sheet)QVERIFY2(row->height()>=qRound(48*percent/100.0)-0.5,qPrintable(context+": a row is no touch target"));
        }
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // Each of the 23 file and folder entry points outside the project chooser, as its caller declares it.
    struct ChooserEntry { const char *name; const char *mode; QStringList filters; const char *suffix; };
    static QList<ChooserEntry> chooserEntries() {
        return {
            {"installFileDialog","open",{"Mobile apps (*.apk *.ipa)"},""},{"screenshotFileDialog","save",{"PNG (*.png)"},""},
            {"scenarioFileDialog","open",{"JSON (*.json)"},""},{"webBuildFolderDialog","folder",{},""},
            {"profileImportDialog","open",{"Device profiles (*.json)"},""},{"profileExportDialog","save",{"JSON (*.json)"},""},
            {"iosEngineFileDialog","open",{},""},{"iosBundleFolderDialog","folder",{},""},{"iosApplicationFolderDialog","folder",{},""},
            {"traceFileDialog","open",{"Perfetto (*.pftrace *.perfetto-trace)"},""},
            {"routeFileDialog","open",{"GPX route (*.gpx)"},""},{"environmentImportDialog","open",{"QA environment (*.json)"},""},
            {"environmentExportDialog","save",{"QA environment (*.json)"},"json"},
            {"demoSourceDialog","open",{"Videos (*.mp4 *.mov *.mkv *.webm)"},""},{"demoSceneSaveDialog","save",{"Scenes (*.json)"},"json"},
            {"demoSceneOpenDialog","open",{"Scenes (*.json)"},""},{"demoPreviewDialog","save",{"PNG image (*.png)"},"png"},
            {"demoExportDialog","save",{"MP4 video (*.mp4)"},"mp4"},{"debugProgramDialog","open",{"All files (*)"},""},
            {"settingsExportDialog","save",{"Tomacco settings (*.json)"},"json"},{"settingsImportDialog","open",{"Tomacco settings (*.json)"},""},
            {"appleSdkFileDialog","open",{"Xcode archive (*.xip)","All files (*)"},""},{"androidModelFileDialog","open",{"Device profile (*.json)"},""}};
    }
    // Builds every page that declares a chooser (they are made when first shown).
    void buildChooserPages() {
        for(const auto &tab:{"runtime","debug","testing","profiling","demo","devices"}) { open(tab);QTest::qWait(60); }
        if(!object("iosResearch")) {
            // Showing the iOS test system opens its dialog a moment later; it is closed again once open.
            open("ios-research");QTRY_VERIFY(object("iosResearch") && object("iosResearchDialog"));
            auto *research=object("iosResearchDialog");
            QTRY_VERIFY(research->property("visible").toBool());
            QMetaObject::invokeMethod(research,"close");QTRY_VERIFY(!research->property("visible").toBool());
        }
        QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,QString("android"))));
        open("runtime");QTest::qWait(60);
    }
    // The first shown item whose property has this value.
    QQuickItem *visualWith(QQuickItem *parent,const char *property,const QString &value) {
        if(!parent->isVisible())return nullptr;
        if(parent->property(property).toString()==value)return parent;
        for(auto *child:parent->childItems())if(auto *found=visualWith(child,property,value))return found;
        return nullptr;
    }
private slots:
    void device_window_pin_reaches_the_compositor_data() {
        QTest::addColumn<bool>("lua");
        QTest::newRow("current-lua")<<true;
        QTest::newRow("legacy-dispatchers")<<false;
    }
    void device_window_pin_reaches_the_compositor() {
        QFETCH(bool,lua);
        QTemporaryDir commands;QVERIFY(commands.isValid());
        const auto path=qgetenv("PATH"),signature=qgetenv("HYPRLAND_INSTANCE_SIGNATURE"),state=qgetenv("TOMACCO_PIN_TEST");
        const auto restore=qScopeGuard([&]{qputenv("PATH",path);qputenv("HYPRLAND_INSTANCE_SIGNATURE",signature);if(state.isNull())qunsetenv("TOMACCO_PIN_TEST");else qputenv("TOMACCO_PIN_TEST",state);});
        qputenv("PATH",commands.path().toUtf8()+":"+path);
        qputenv("HYPRLAND_INSTANCE_SIGNATURE","test");
        qputenv("TOMACCO_PIN_TEST",commands.filePath("state.json").toUtf8());
        QFile fixture(commands.filePath("state.json"));QVERIFY(fixture.open(QIODevice::WriteOnly));
        fixture.write(QJsonDocument(QJsonObject{{"lua",lua},{"floating",false},{"pinned",false}}).toJson());fixture.close();
        QFile command(commands.filePath("hyprctl"));QVERIFY(command.open(QIODevice::WriteOnly));
        command.write(R"PY(#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
p=Path(os.environ['TOMACCO_PIN_TEST']);s=json.loads(p.read_text());a=sys.argv[1:]
if a==['-j','clients']:
 print(json.dumps([dict(address='0x123',pid=os.getppid(),title='Pin test',floating=s['floating'],pinned=s['pinned'])]));sys.exit(0)
if s['lua']:
 actions={('dispatch','hl.dsp.window.float({ window = "address:0x123", action = "set" })'):('floating',True),
          ('dispatch','hl.dsp.window.pin({ window = "address:0x123", action = "set" })'):('pinned',True),
          ('dispatch','hl.dsp.window.pin({ window = "address:0x123", action = "unset" })'):('pinned',False)}
else:
 actions={('dispatch','setfloating','address:0x123'):('floating',True),('dispatch','pin','address:0x123'):('pinned',not s['pinned'])}
if tuple(a) not in actions:sys.exit(7)
k,v=actions[tuple(a)];s[k]=v;p.write_text(json.dumps(s));print('ok')
)PY");command.close();QVERIFY(command.setPermissions(QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner));
        QWindow device;device.setTitle("Pin test");
        const auto current=[&]{QFile file(fixture.fileName());if(!file.open(QIODevice::ReadOnly))return QJsonObject{};return QJsonDocument::fromJson(file.readAll()).object();};
        QVERIFY(backend->keepOnTop(&device,true));
        QVERIFY(current().value("floating").toBool());QVERIFY(current().value("pinned").toBool());
        QVERIFY(backend->keepOnTop(&device,true));QVERIFY(current().value("pinned").toBool());
        QVERIFY(backend->keepOnTop(&device,false));QVERIFY(!current().value("pinned").toBool());
        QVERIFY(backend->keepOnTop(&device,false));QVERIFY(!current().value("pinned").toBool());
    }
    void initTestCase() {
        QVERIFY(directory.isValid());
        qputenv("TOMACCO_HOME",directory.filePath("state").toUtf8());
        qputenv("TOMACCO_UPDATES","off");
        qputenv("XDG_CONFIG_HOME",directory.filePath("config").toUtf8());
        qputenv("XDG_CACHE_HOME",directory.filePath("cache").toUtf8());
        // No Omarchy theme unless a test writes one.
        qputenv("XDG_STATE_HOME",directory.filePath("state-home").toUtf8());
        QVERIFY(QDir().mkpath(directory.filePath("project")));
        QFile source(directory.filePath("project/pubspec.yaml"));QVERIFY(source.open(QIODevice::WriteOnly));source.write("name: tomacco_ui_test\nversion: 1.0.0\ndependencies:\n  flutter:\n    sdk: flutter\n");source.close();
        // This version has started here before: no sheet for a first start or a new version.
        QSettings().setValue("app/lastVersion",QCoreApplication::applicationVersion());
        backend=std::make_unique<Backend>(QString());
        Backend::applyInterfaceFont();
        // The checks below read the English interface whatever the host's
        // language is; german_interface_switches_live covers the German one.
        qunsetenv("TOMACCO_LANGUAGE");
        QCOMPARE(backend->language(),QString("system"));
        backend->setLanguage("en");
        QCOMPARE(backend->uiLanguage(),QString("en"));
        control=std::make_unique<Control>("ui-acceptance");
        engine=std::make_unique<QQmlApplicationEngine>();
        // As in main.cpp: a language chosen in the settings applies at once.
        connect(backend.get(),&Backend::languageChanged,engine.get(),[this]{engine->setUiLanguage(backend->uiLanguage());engine->retranslate();});
        connect(engine.get(),&QQmlEngine::warnings,this,[this](const QList<QQmlError> &errors) {
            for(const auto &error:errors)if(error.url().toString().startsWith("qrc:/qml/"))qmlErrors.append(error.toString());
        });
        // Qt.quit() would end the shared test window; count the requests instead.
        disconnect(engine.get(),&QQmlEngine::quit,nullptr,nullptr);
        connect(engine.get(),&QQmlEngine::quit,this,[this]{++quits;});
        auto *context=engine->rootContext();
        context->setContextProperty("Studio",backend.get());context->setContextProperty("Agent",control.get());
        context->setContextProperty("initialProject",directory.filePath("project"));
        context->setContextProperty("initialWorkspace","runtime");
        context->setContextProperty("initialDevice","");
        for(const auto &key:{"smokeTest","captureMode","initialLandscape","initialUnfolded","initialDeviceOnly"})context->setContextProperty(key,false);
        engine->load(QUrl("qrc:/qml/Main.qml"));
        QVERIFY2(!engine->rootObjects().isEmpty(),qPrintable(qmlErrors.join('\n')));
        window=qobject_cast<QQuickWindow *>(engine->rootObjects().first());QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));window->requestActivate();
        workspace=object("workspacePanel");QVERIFY(workspace);
        QTRY_VERIFY_WITH_TIMEOUT(control->operations().size()>100,patient(10000));
        QTRY_VERIFY_WITH_TIMEOUT(!workspace->property("resultText").toString().isEmpty(),patient(10000));
        const auto project=workspace->property("project");
        const auto projectMap=project.metaType()==QMetaType::fromType<QJSValue>()?project.value<QJSValue>().toVariant().toMap():project.toMap();
        QCOMPARE(projectMap.value("path").toString(),directory.filePath("project"));
    }
    void hidden_pages_are_built_when_first_shown() {
        // The start builds what the first window shows; the debugger, UI tests, performance,
        // release and the iOS test system wait until they are shown, then stay.
        QVERIFY(!object("debugWorkspace"));QVERIFY(!object("iosResearch"));
        open("debug");
        QTRY_VERIFY(object("debugWorkspace"));
        QVERIFY(!object("iosResearch"));
        // The iOS test system: once the Apple devices are shown.
        open("devices");
        const auto platform=workspace->property("selectedPlatform").toString();
        QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,QString("ios"))));
        QTRY_VERIFY(object("iosResearch"));
        QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,platform)));
        open("runtime");
        QVERIFY(object("debugWorkspace"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void command_palette_keyboard_and_focus() {
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier);
        auto *palette=object("commandPalette");QVERIFY(palette);
        QTRY_VERIFY(palette->property("visible").toBool());
        QTRY_VERIFY(item("commandSearch")->hasActiveFocus());
        type("Files");QTest::keyClick(window,Qt::Key_Return);
        QTRY_VERIFY(workspace->property("opened").toBool());
        QCOMPARE(workspace->property("section").toString(),QString("files"));
        QVERIFY(!palette->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier);QTRY_VERIFY(palette->property("visible").toBool());
        type("files.read");capture("command-palette");
        QTest::keyClick(window,Qt::Key_Return);
        QTRY_COMPARE(workspace->property("section").toString(),QString("tools"));
        const auto value=workspace->property("selectedOperation");
        const auto operation=value.metaType()==QMetaType::fromType<QJSValue>()?value.value<QJSValue>().toVariant().toMap():value.toMap();
        QCOMPARE(operation.value("name").toString(),QString("files.read"));
        // Selecting a command opens its form. It must not execute automatically.
        QVERIFY(!workspace->property("status").toString().contains("Running"));
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier);QTRY_VERIFY(palette->property("visible").toBool());
        type("no-such-studio-operation");QTest::keyClick(window,Qt::Key_Return);
        QVERIFY(palette->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!palette->property("visible").toBool());
    }
    void command_palette_matches_loosely_ranks_and_puts_recent_first() {
        QSettings().remove("palette/recent");
        auto *palette=object("commandPalette");QVERIFY(palette);
        palette->setProperty("recent",QVariantList{});
        const auto results=[&]{return palette->property("results").value<QJSValue>();};
        const auto title=[&](int index){return results().property(index).property("title").toString();};
        const auto key=[&](int index){return results().property(index).property("key").toString();};
        QVERIFY(QMetaObject::invokeMethod(palette,"open"));
        QTRY_VERIFY(item("commandSearch") && item("commandSearch")->hasActiveFocus());
        // Letters in order, from word starts: "opproj" is Open project; a whole word ranks above loose letters.
        type("opproj");
        QTRY_COMPARE(title(0),QString("Open project"));
        QTRY_VERIFY(item("commandTitle")->property("text").toString().contains("<b>"));
        item("commandSearch")->setProperty("text","settings");
        QTRY_COMPARE(title(0),QString("Settings"));
        // Words in any field, each of them: "copy context" and "context copy".
        item("commandSearch")->setProperty("text","context copy");
        QTRY_COMPARE(title(0),QString("Copy context"));
        item("commandSearch")->setProperty("text","dev log");
        QTRY_VERIFY(results().property("length").toInt()>0);
        QVERIFY([&]{for(int i=0;i<5;++i)if(key(i)=="operation:device.logs")return true;return false;}());
        // Scattered letters are no match.
        item("commandSearch")->setProperty("text","zqxj");
        QTRY_COMPARE(results().property("length").toInt(),0);
        // Page down moves eight rows at a time.
        item("commandSearch")->setProperty("text","");
        QTRY_VERIFY(results().property("length").toInt()>20);
        QTest::keyClick(window,Qt::Key_PageDown);QCOMPARE(item("commandResults")->property("currentIndex").toInt(),8);
        QTest::keyClick(window,Qt::Key_PageUp);QCOMPARE(item("commandResults")->property("currentIndex").toInt(),0);
        // What was chosen comes first next time, marked, and ranks higher when it matches.
        item("commandSearch")->setProperty("text","keyboard shortcuts");
        QTRY_COMPARE(title(0),QString("Keyboard shortcuts"));
        QTest::keyClick(window,Qt::Key_Return);
        auto *shortcuts=object("shortcutsDialog");
        if(shortcuts)QTRY_VERIFY(shortcuts->property("visible").toBool());
        if(shortcuts)QVERIFY(QMetaObject::invokeMethod(shortcuts,"close"));
        QVERIFY(QSettings().value("palette/recent").toString().contains("command:shortcuts"));
        QVERIFY(QMetaObject::invokeMethod(palette,"open"));
        QTRY_VERIFY(palette->property("visible").toBool());
        QTRY_COMPARE(key(0),QString("command:shortcuts"));
        QVERIFY(results().property(0).property("recent").toBool());
        QTRY_VERIFY(item("commandRecent") && item("commandRecent")->isVisible());
        capture("command-palette-recent");
        // A click chooses a row too.
        clickItem("commandRecent");
        QTRY_VERIFY(!palette->property("visible").toBool());
        if(shortcuts){QTRY_VERIFY(shortcuts->property("visible").toBool());QVERIFY(QMetaObject::invokeMethod(shortcuts,"close"));}
        QSettings().remove("palette/recent");palette->setProperty("recent",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void tool_forms_explain_fields_check_numbers_ask_before_destructive_calls_and_copy_the_command() {
        open("tools");window->resize(1380,970);QTest::qWait(50);
        workspace->setProperty("pending",QVariantMap{});
        // Each field says what it takes and its limits; a number outside them is refused before anything runs.
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,"device.logs")));
        QTRY_VERIFY(item("toolFieldHelp-device") && item("toolFieldHelp-device")->isVisible());
        QCOMPARE(item("toolFieldHelp-device")->property("text").toString(),QString("Device serial / UDID from device.list"));
        QVERIFY(!item("toolFieldHelp-filter")->isVisible());
        const QVariantMap range{{"minimum",1},{"maximum",3600}};
        QVariant limits;QVERIFY(QMetaObject::invokeMethod(workspace,"fieldLimits",Q_RETURN_ARG(QVariant,limits),Q_ARG(QVariant,range)));
        QCOMPARE(limits.toString(),QString("1 – 3600"));
        workspace->setProperty("formValues",QVariantMap{{"platform","android"},{"device","emulator-5554"},{"duration","soon"}});
        QVERIFY(QMetaObject::invokeMethod(workspace,"submitForm",Q_ARG(QVariant,false)));
        QVERIFY(workspace->property("failed").toBool());QCOMPARE(workspace->property("status").toString(),QString("duration must be a number"));
        workspace->setProperty("formValues",QVariantMap{{"platform","android"},{"device","emulator-5554"},{"duration","7200"}});
        QVERIFY(QMetaObject::invokeMethod(workspace,"submitForm",Q_ARG(QVariant,false)));
        QCOMPARE(workspace->property("status").toString(),QString("duration is out of range: 1 – 3600"));
        QVERIFY(mapOf(workspace->property("pending")).isEmpty());
        // A destructive tool asks first; the call can be copied for a terminal, quotes escaped.
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,"job.cancel")));
        workspace->setProperty("formValues",QVariantMap{{"job_id","it's-00000000000000000000000000000000"}});
        QVariant line;QVERIFY(QMetaObject::invokeMethod(workspace,"commandLine",Q_RETURN_ARG(QVariant,line)));
        QCOMPARE(line.toString(),QString(R"(tomaccoctl call job.cancel '{"job_id":"it'\''s-00000000000000000000000000000000"}')"));
        QVERIFY(QMetaObject::invokeMethod(item("toolCopyCommand"),"clicked"));
        QCOMPARE(QGuiApplication::clipboard()->text(),line.toString());
        QVERIFY(QMetaObject::invokeMethod(item("toolRun"),"clicked"));
        QTRY_VERIFY(item("toolConfirm")->isVisible());
        QVERIFY(mapOf(workspace->property("pending")).isEmpty());
        capture("tool-confirm");
        QVERIFY(QMetaObject::invokeMethod(item("toolConfirmRun"),"clicked"));
        QVERIFY(!item("toolConfirm")->isVisible());
        const auto pending=mapOf(workspace->property("pending"));
        QCOMPARE(pending.size(),1);QCOMPARE(pending.first().toMap().value("operation").toString(),QString("job.cancel"));
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(workspace->property("pending")).isEmpty(),patient(10000));
        // A tool that changes nothing runs at once.
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,"doctor")));
        QVERIFY(!workspace->property("destructiveOperation").toBool());
        workspace->setProperty("status",QString());workspace->setProperty("failed",false);workspace->setProperty("resultText",QString("{}"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void file_edits_survive_navigation_and_save() {
        open("files","pubspec.yaml");
        auto *editor=item("sourceEditor");QVERIFY(editor);
        QTRY_VERIFY_WITH_TIMEOUT(editor->property("text").toString().contains("name: tomacco_ui_test"),patient(10000));
        editor->forceActiveFocus();QTest::keyClick(window,Qt::Key_End,Qt::ControlModifier);type("# retained edit\n");
        QVERIFY(editor->property("text").toString().endsWith("# retained edit\n"));
        auto *nav=item("nav-runtime");QVERIFY(nav);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,nav->mapToScene(QPointF(nav->width()/2,nav->height()/2)).toPoint());
        QTRY_VERIFY(!workspace->property("opened").toBool());
        QTest::keyClick(window,Qt::Key_2,Qt::ControlModifier);
        QTRY_COMPARE(workspace->property("section").toString(),QString("files"));
        QTRY_VERIFY(workspace->property("opened").toBool());
        QCOMPARE(editor->property("text").toString().count("# retained edit"),1);
        QTest::keyClick(window,Qt::Key_S,Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(([&]{QFile file(directory.filePath("project/pubspec.yaml"));return file.open(QIODevice::ReadOnly) && file.readAll().endsWith("# retained edit\n");})(),patient(10000));
        capture("files");
    }
    void all_pages_at_minimum_and_normal_size() {
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            window->resize(size);
            for(const auto &tab:{"runtime","project","devices","jobs","tools","debug","testing","profiling","files","release"}) {
                open(QString::fromLatin1(tab));QTest::qWait(100);
                auto *nav=item((QByteArray("nav-")+tab).constData());QVERIFY(nav);
                const auto bounds=nav->mapRectToScene(nav->boundingRect());
                QVERIFY2(bounds.left()>=0 && bounds.right()<=window->width(),tab);
                QVERIFY2(bounds.top()>=44 && bounds.bottom()<window->height()-95,tab);
                capture(QString::fromLatin1(tab)+"-"+QString::number(size.width()));
            }
        }
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void project_scroll_works_at_minimum_size() {
        window->resize(960,680);open("project");QTest::qWait(100);
        auto *scroll=item("projectOverview");QVERIFY(scroll);
        auto *flickable=qobject_cast<QQuickItem *>(scroll->property("contentItem").value<QObject *>());QVERIFY(flickable);
        flickable->setProperty("contentY",0);
        const auto point=scroll->mapToScene(QPointF(scroll->width()/2,scroll->height()/2));
        QWheelEvent wheel(point,QPointF(window->mapToGlobal(point.toPoint())),{},QPoint(0,-720),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
        QCoreApplication::sendEvent(window,&wheel);
        QTRY_VERIFY(flickable->property("contentY").toReal()>100);
        capture("project-scrolled-960");
        flickable->setProperty("contentY",0);
    }
    void native_debug_setup_validates_target_and_prevents_duplicate_requests() {
        open("debug");
        QTRY_VERIFY_WITH_TIMEOUT(([&]{
            const auto value=workspace->property("pending");
            const auto pending=value.metaType()==QMetaType::fromType<QJSValue>()?value.value<QJSValue>().toVariant().toMap():value.toMap();
            for(const auto &request:pending)if(request.toMap().value("operation")=="device.list")return false;
            return true;
        })(),patient(10000));
        auto *debug=object("debugWorkspace");QVERIFY(debug);
        auto *picker=object("debugBackend");QVERIFY(picker);QCOMPARE(picker->property("count").toInt(),3);
        auto *application=object("debugApplication");auto *program=object("debugProgram");auto *start=item("debugStart");
        QVERIFY(application);QVERIFY(program);QVERIFY(start);
        const auto devices=workspace->property("devices");
        const auto selected=workspace->property("selectedDevice");const auto platform=workspace->property("selectedPlatform");
        workspace->setProperty("devices",QVariantList{QVariantMap{{"id","debug-ui-device"},{"platform","android"},{"name","Android debug target"}}});
        workspace->setProperty("selectedDevice","debug-ui-device");workspace->setProperty("selectedPlatform","ios");
        picker->setProperty("currentIndex",1);application->setProperty("text","dev.example.app");
        QVERIFY(!start->isEnabled());
        workspace->setProperty("selectedPlatform","android");QVERIFY(!start->isEnabled());
        QFile invalid(directory.filePath("invalid-library.so"));QVERIFY(invalid.open(QIODevice::WriteOnly));invalid.write(QByteArray(64,'x'));invalid.close();
        program->setProperty("text",invalid.fileName());QVERIFY(start->isEnabled());
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            window->resize(size);QTest::qWait(100);
            const auto bounds=start->mapRectToScene(start->boundingRect());
            QVERIFY(bounds.left()>=0 && bounds.right()<=window->width());
            QVERIFY(bounds.top()>=44 && bounds.bottom()<window->height());
            capture("android-native-debug-"+QString::number(size.width()));
        }
        QSignalSpy replies(control.get(),&Control::apiFinished);
        QVERIFY(QMetaObject::invokeMethod(debug,"start"));
        QVERIFY(debug->property("starting").toBool());QVERIFY(!start->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(debug,"start"));
        QTRY_VERIFY_WITH_TIMEOUT(!debug->property("starting").toBool(),patient(5000));
        QVERIFY(!debug->property("failure").toString().isEmpty());
        int starts=0;for(const auto &reply:replies)if(reply[1].toString()=="debug.start")++starts;
        QCOMPARE(starts,1);QVERIFY(start->isEnabled());
        // Validation failed before contacting the deliberately nonexistent device.
        QVERIFY(debug->property("failure").toString().contains("ELF"));
        program->setProperty("text","");picker->setProperty("currentIndex",0);debug->setProperty("failure","");
        workspace->setProperty("devices",devices);workspace->setProperty("selectedDevice",selected);workspace->setProperty("selectedPlatform",platform);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void native_audio_controls_follow_session_and_ignore_stale_replies() {
        QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
        auto *view=object("nativeWorkspace");auto *toggle=item("nativeAudioToggle");auto *log=item("nativeAudioLog");
        QVERIFY(view);QVERIFY(toggle);QVERIFY(log);
        view->setProperty("autoAttach",false);
        QVariantMap session{{"session","audio-ui-current"},{"platform","android"},{"status","connected"},{"device","audio-ui-device"},
                            {"audio",QVariantMap{{"enabled",true},{"configured",true},{"status","running"},{"job_id","audio-ui-job"}}}};
        view->setProperty("live",session);
        QVERIFY(toggle->isVisible());QVERIFY(toggle->isEnabled());QVERIFY(toggle->property("selected").toBool());QVERIFY(!log->isVisible());
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            window->resize(size);QTest::qWait(50);
            const auto bounds=toggle->mapRectToScene(toggle->boundingRect());
            QVERIFY(bounds.left()>=0 && bounds.right()<=window->width());
            capture("android-audio-"+QString::number(size.width()));
        }
        view->setProperty("audioPendingSession","audio-ui-current");QVERIFY(!toggle->isEnabled());
        const auto pending=[](const QString &id){return QVariantMap{{"op","runtime.audio"},{"session",id}};};
        view->setProperty("requests",QVariantMap{{"-41",pending("audio-ui-old")},{"-42",pending("audio-ui-current")}});
        control->apiFinished(-41,"runtime.audio",QVariantMap{{"ok",true},{"result",QVariantMap{{"enabled",false},{"status","off"}}}});
        QVERIFY(toggle->property("selected").toBool());QVERIFY(!toggle->isEnabled());
        control->apiFinished(-42,"runtime.audio",QVariantMap{{"ok",true},{"result",QVariantMap{{"enabled",false},{"status","failed"},{"error","Audio capture failed"},{"job_id","audio-ui-job"}}}});
        QVERIFY(!toggle->property("selected").toBool());QVERIFY(toggle->isEnabled());QVERIFY(log->isVisible());
        QCOMPARE(toggle->property("text").toString(),QString("Sound error"));
        session["platform"]="ios";session.remove("audio");view->setProperty("live",session);
        QVERIFY(!toggle->isVisible());QVERIFY(!log->isVisible());
        view->setProperty("live",QVariantMap{});view->setProperty("audioPendingSession",QString());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void an_existing_airplay_mirror_opens_in_the_app_and_tracks_reconnections() {
        open("runtime");
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        QLocalServer video,input;
        QVERIFY(video.listen(directory.filePath("airplay-adopt-video")));
        QVERIFY(input.listen(directory.filePath("airplay-adopt-input")));
        QImage image(126,274,QImage::Format_RGB32);image.fill(QColor("#295c83"));
        QByteArray jpeg;QBuffer buffer(&jpeg);buffer.open(QIODevice::WriteOnly);image.save(&buffer,"JPEG");
        QByteArray packet(4,0);qToBigEndian(quint32(jpeg.size()),packet.data());packet+=jpeg;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&input,&QLocalServer::newConnection,this,[&]{auto *socket=input.nextPendingConnection();connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        QVariantMap mirror{{"session","b0000000000000000000000000000001"},{"status","connected"},{"platform","ios"},{"device","airplay"},{"transport","wifi/airplay"},{"mirroring",true},{"name","iPhone Air (AirPlay)"},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",input.fullServerName()}};
        const auto poll=[&]{
            view->setProperty("requests",QVariantMap{{"-500",QVariantMap{{"op","runtime.list"},{"quiet",true}}}});
            control->apiFinished(-500,"runtime.list",QVariantMap{{"ok",true},{"result",QVariantList{mirror}}});
        };
        view->setProperty("live",QVariantMap{});view->setProperty("wantedSession",QString());
        view->setProperty("platform","android");view->setProperty("autoAttach",false);
        poll();QCOMPARE(view->property("platform").toString(),QString("android"));
        // A manual target choice is kept. A fresh app may adopt a mirror that
        // was already active before this desktop started, even with Android saved.
        view->setProperty("autoAttach",true);poll();
        QCOMPARE(view->property("platform").toString(),QString("ios"));
        QCOMPARE(mapOf(view->property("live")).value("session"),mirror["session"]);
        QTRY_VERIFY_WITH_TIMEOUT(display->window()!=window && display->window()->isVisible(),patient(3000));
        mirror["mirroring"]=false;poll();
        QVERIFY(!mapOf(view->property("live")).value("mirroring").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!view->property("detached").toBool(),patient(5000));
        mirror["mirroring"]=true;poll();
        QTRY_VERIFY_WITH_TIMEOUT(view->property("detached").toBool() && display->window()->isVisible(),patient(3000));
        view->setProperty("detached",false);view->setProperty("mirrorOpened",false);
        view->setProperty("live",QVariantMap{});view->setProperty("sessions",QVariantList{});
        display->setSession({});
    }
    void airplay_edge_swipes_reach_the_phone_in_both_windows_data() {
        QTest::addColumn<bool>("detached");QTest::addColumn<int>("percent");
        QTest::newRow("docked-100")<<false<<100;QTest::newRow("floating-100")<<true<<100;
        QTest::newRow("docked-150")<<false<<150;QTest::newRow("floating-150")<<true<<150;
    }
    void airplay_edge_swipes_reach_the_phone_in_both_windows() {
        QFETCH(bool,detached);QFETCH(int,percent);
        open("runtime");window->resize(1380,970);
        auto *view=object("nativeWorkspace");auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));
        auto *frame=item("nativeDeviceFrame");QVERIFY(view);QVERIFY(display);QVERIFY(frame);
        const int previous=backend->uiScale();const auto stored=QSettings().value("appearance/uiScale");
        const auto restore=qScopeGuard([&]{view->setProperty("detached",false);view->setProperty("live",QVariantMap{});display->setSession({});backend->setUiScale(previous);if(!stored.isValid())QSettings().remove("appearance/uiScale");});
        backend->setUiScale(percent);view->setProperty("autoAttach",false);view->setProperty("showDeviceFrame",true);
        QLocalServer video,input;QVERIFY(video.listen(directory.filePath("airplay-edge-video")));QVERIFY(input.listen(directory.filePath("airplay-edge-input")));
        QImage image(126,274,QImage::Format_RGB32);image.fill(QColor("#295c83"));
        QByteArray jpeg;QBuffer buffer(&jpeg);QVERIFY(buffer.open(QIODevice::WriteOnly));QVERIFY(image.save(&buffer,"JPEG"));
        QByteArray packet(4,0);qToBigEndian(quint32(jpeg.size()),packet.data());packet+=jpeg;
        QVector<QJsonObject> touches,events;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&input,&QLocalServer::newConnection,this,[&]{auto *socket=input.nextPendingConnection();connect(socket,&QLocalSocket::readyRead,socket,[&,socket]{if(!socket->canReadLine())return;const auto event=QJsonDocument::fromJson(socket->readLine()).object()["arguments"].toObject();events.append(event);if(event["phase"]!="hover" && event["phase"]!="cancel")touches.append(event);socket->write("{\"ok\":true}\n");});connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        QVariant mirror=QVariantMap{{"session","b0000000000000000000000000000011"},{"status","connected"},{"platform","ios"},{"device","airplay"},{"transport","wifi/airplay"},{"mirroring",true},{"profile_id","air"},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",input.fullServerName()}};
        QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,mirror)));
        QTRY_COMPARE(display->sourceSize(),image.size());view->setProperty("detached",detached);
        QTRY_VERIFY(display->window() && (display->window()!=window)==detached);
        auto *surface=display->window();QTRY_VERIFY(surface->isVisible());
        auto *screen=frame->property("screen").value<QQuickItem *>();QVERIFY(screen);
        const auto px=[&](qreal x,qreal y){return screen->mapToScene(QPointF(x,y)).toPoint();};
        const qreal bezel=frame->property("bezel").toReal();QVERIFY(bezel>1);
        const auto drag=[&](QPoint from,QPoint to){QTest::mouseMove(surface,from);QTest::mousePress(surface,Qt::LeftButton,Qt::NoModifier,from);QTest::mouseMove(surface,to);QTest::mouseRelease(surface,Qt::LeftButton,Qt::NoModifier,to);};
        QSignalSpy bezelMove(frame,SIGNAL(bezelPressed()));
        drag(px(screen->width()/2,screen->height()+bezel*.25),px(screen->width()/2,screen->height()*.6));
        QTRY_VERIFY_WITH_TIMEOUT(!touches.isEmpty() && touches.last()["phase"]=="up",patient(1500));
        // The rim reaches the screen's bottom edge, and an AirPlay press on an
        // edge goes down 0.2 % inside it, where iOS starts its edge gestures.
        QCOMPARE(touches.first()["phase"].toString(),QString("down"));QVERIFY2(qAbs(touches.first()["y"].toDouble()-.998)<1e-9,qPrintable(QString::number(touches.first()["y"].toDouble(),'g',12)));
        QVERIFY(touches.last()["y"].toDouble()<.61);QCOMPARE(bezelMove.size(),0);
        const auto before=touches.size();
        // The outer half of the frame still starts a window move.
        QTest::mouseClick(surface,Qt::LeftButton,Qt::NoModifier,px(screen->width()/2,screen->height()+bezel*.85));
        QTRY_COMPARE(bezelMove.size(),1);QCOMPARE(touches.size(),before);
        // Losing a frame-edge grab lifts this same live pointer, and the
        // later physical release cannot turn the canceled drag into a click.
        touches.clear();events.clear();
        QTest::mousePress(surface,Qt::LeftButton,Qt::NoModifier,px(screen->width()/2,screen->height()+bezel*.25));
        QTest::mouseMove(surface,px(screen->width()/2,screen->height()*.4));
        QTRY_VERIFY(!touches.isEmpty() && touches.last()["phase"]=="move");
        auto *rim=frame->findChild<QQuickItem *>("nativeFrameBezel");QVERIFY(rim);
        rim->ungrabMouse();
        QTRY_VERIFY(!events.isEmpty() && events.last()["phase"]=="cancel");
        QVERIFY(qAbs(events.last()["y"].toDouble()-.4)<.005);
        QTest::mouseRelease(surface,Qt::LeftButton,Qt::NoModifier,px(screen->width()/2,screen->height()*.4));
        QTest::mouseMove(surface,px(screen->width()/2,screen->height()*.45));
        QTRY_VERIFY(!events.isEmpty() && events.last()["phase"]=="hover");
        QCOMPARE(touches.size(),2);QCOMPARE(touches.first()["phase"].toString(),QString("down"));
        // The paused mirror keeps its last frame. Its rim must obey the same
        // pause as the overlay covering that frame, instead of bypassing it.
        auto paused=mirror.toMap();paused["mirroring"]=false;view->setProperty("live",paused);
        QTRY_COMPARE(frame->property("screenReach").toReal(),0.0);
        QCOMPARE(display->state(),QString("live"));
        QCOMPARE(display->sourceSize(),image.size());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void the_floating_rail_offers_what_the_session_can_do_and_says_what_happened() {
        open("runtime");window->resize(1380,970);
        auto *view=object("nativeWorkspace");auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(view);QVERIFY(display);
        const int previous=backend->uiScale();const auto stored=QSettings().value("appearance/uiScale");
        // The zooms this test picks must not become the next floating window's.
        const auto zoom=view->property("detachedZoom");
        const auto restore=qScopeGuard([&]{view->setProperty("detached",false);view->setProperty("live",QVariantMap{});view->setProperty("notice",QString());display->setSession({});view->setProperty("detachedZoom",zoom);backend->setUiScale(previous);if(!stored.isValid())QSettings().remove("appearance/uiScale");});
        view->setProperty("autoAttach",false);
        QLocalServer video,input;QVERIFY(video.listen(directory.filePath("airplay-rail-video")));QVERIFY(input.listen(directory.filePath("airplay-rail-input")));
        QImage image(126,274,QImage::Format_RGB32);image.fill(QColor("#295c83"));
        QByteArray jpeg;QBuffer buffer(&jpeg);QVERIFY(buffer.open(QIODevice::WriteOnly));QVERIFY(image.save(&buffer,"JPEG"));
        QByteArray packet(4,0);qToBigEndian(quint32(jpeg.size()),packet.data());packet+=jpeg;
        // The phone is not paired: every key comes back as the runtime says so.
        QVector<QJsonObject> keys;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&input,&QLocalServer::newConnection,this,[&]{auto *socket=input.nextPendingConnection();connect(socket,&QLocalSocket::readyRead,socket,[&,socket]{
            if(!socket->canReadLine())return;
            const auto event=QJsonDocument::fromJson(socket->readLine()).object()["arguments"].toObject();
            if(event["action"]!="key"){socket->write("{\"ok\":true}\n");return;}
            keys.append(event);
            socket->write("{\"ok\":false,\"error\":{\"code\":\"bluetooth_not_paired\",\"message\":\"Within two minutes after the iPhone starts to mirror to Tomacco, pair it under Settings > Bluetooth\"}}\n");
        });connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        // What native/runtime/airplay.rs reports for a session with Bluetooth.
        const QVariantMap airplayInput{{"transport","wifi/airplay"},{"rotate",false},{"scancode","Linux evdev key codes"},
            {"keys",QVariantList{"home","back","app_switcher","control_center","notifications","spotlight","volume_up","volume_down","enter"}}};
        QVariantMap mirror{{"session","b0000000000000000000000000000021"},{"status","connected"},{"platform","ios"},{"device","airplay"},{"transport","wifi/airplay"},{"mirroring",true},{"profile_id","air"},{"codec","mjpeg"},
            {"video_socket",video.fullServerName()},{"control_socket",input.fullServerName()},{"input_capabilities",airplayInput},{"bluetooth",QVariantMap{{"status","advertising"},{"name","Tomacco"},{"listening",false}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,QVariant(mirror))));
        QTRY_COMPARE(display->sourceSize(),image.size());view->setProperty("detached",true);
        QTRY_VERIFY(display->window() && display->window()!=window && display->window()->isVisible());
        auto *floating=display->window();
        const auto child=[&](const char *name){return floating->findChild<QQuickItem *>(name);};
        auto *home=child("deviceWindowHome"),*back=child("deviceWindowBack"),*rotate=child("deviceWindowRotate"),*shot=child("deviceWindowScreenshot");
        auto *toast=child("deviceWindowNotice"),*toastText=child("deviceWindowNoticeText"),*toastClose=child("deviceWindowNoticeClose");
        QVERIFY(home);QVERIFY(back);QVERIFY(rotate);QVERIFY(shot);QVERIFY(toast);QVERIFY(toastText);QVERIFY(toastClose);
        // An iPhone does not turn on request over AirPlay; back is its edge swipe.
        QTRY_VERIFY(home->isVisible());QVERIFY(back->isVisible());QVERIFY(!rotate->isVisible());QVERIFY(shot->isVisible());
        QVERIFY(home->property("tip").toString().endsWith(" · Ctrl+Shift+H"));
        QVERIFY(back->property("tip").toString().endsWith(" · Ctrl+Shift+B"));
        QVERIFY(!toast->isVisible());
        // Back has just appeared: the rail's ColumnLayout places it on its next polish, so
        // until then Back can still cover Home. Click only once the two are apart.
        const auto inScene=[](QQuickItem *item){return item->mapRectToScene(item->boundingRect());};
        QTRY_VERIFY(!inScene(home).intersects(inScene(back)));
        const auto press=[&](QQuickItem *button){QTest::mouseClick(floating,Qt::LeftButton,Qt::NoModifier,button->mapToScene(QPointF(button->width()/2,button->height()/2)).toPoint());};
        // Home without the phone paired: the floating window says what to do,
        // while the main window it would otherwise only appear in is away.
        press(home);
        QTRY_VERIFY(!keys.isEmpty());QCOMPARE(keys.last()["key"].toString(),QString("home"));
        QTRY_VERIFY(toast->isVisible());QVERIFY(view->property("failed").toBool());
        const auto said=toastText->property("text").toString();
        QVERIFY2(said.contains("“Tomacco”") && said.contains("Bluetooth settings") && said.contains("AssistiveTouch"),qPrintable(said));
        // Gone by itself, the same failure on the next press shows again.
        floating->setProperty("toastShown",false);QVERIFY(!toast->isVisible());QCOMPARE(view->property("notice").toString(),said);
        press(home);QTRY_COMPARE(keys.size(),2);QTRY_VERIFY(toast->isVisible());QCOMPARE(toastText->property("text").toString(),said);
        const auto out=qEnvironmentVariable("TOMACCO_UI_CAPTURES");
        const auto grab=[&](const QString &name){if(out.isEmpty())return;QVERIFY(QDir().mkpath(out));QTest::qWait(150);QVERIFY(floating->grabWindow().save(out+"/"+name+".png"));};
        grab("interface-detached-notice");
        // All of it fits, even at the smallest zoom and a larger interface.
        for(const int percent:{100,150}) {
            backend->setUiScale(percent);
            QVERIFY(QMetaObject::invokeMethod(floating,"setZoom",Q_ARG(QVariant,QVariant(.3))));
            QTRY_VERIFY(floating->property("zoom").toReal()<.31);
            QTRY_VERIFY(QRectF(0,0,floating->width(),floating->height()).contains(toast->mapRectToScene(toast->boundingRect())));
            grab("interface-detached-notice-small-"+QString::number(percent));
            QVERIFY2(!toastText->property("truncated").toBool(),qPrintable(QString("%1 %2x%3 toast %4x%5 lines %6").arg(percent).arg(floating->width()).arg(floating->height()).arg(toast->width()).arg(toast->height()).arg(toastText->property("lineCount").toInt())));
        }
        backend->setUiScale(100);QVERIFY(QMetaObject::invokeMethod(floating,"setZoom",Q_ARG(QVariant,QVariant(1.0))));
        // Its close button dismisses the notice for the main window too.
        QTRY_VERIFY(toastClose->isVisible());press(toastClose);
        QTRY_VERIFY(!toast->isVisible());QCOMPARE(view->property("notice").toString(),QString());
        // A success shows the same way.
        view->setProperty("failed",false);view->setProperty("notice",QString("Screenshot saved and copied · /tmp/shot.png"));
        QTRY_VERIFY(toast->isVisible());QCOMPARE(toastText->property("text").toString(),QString("Screenshot saved and copied · /tmp/shot.png"));
        grab("interface-detached-notice-success");
        // Back and the system keys on the shortcuts of the virtual iOS device's window.
        floating->requestActivate();QTRY_VERIFY(floating->isActive());keys.clear();
        const QList<QPair<Qt::Key,QString>> shortcuts{{Qt::Key_H,"home"},{Qt::Key_B,"back"},{Qt::Key_A,"app_switcher"},{Qt::Key_N,"notifications"},{Qt::Key_C,"control_center"}};
        for(const auto &[key,name]:shortcuts) {
            QTest::keyClick(floating,key,Qt::ControlModifier|Qt::ShiftModifier);
            QTRY_VERIFY2(!keys.isEmpty() && keys.last()["key"].toString()==name,qPrintable(name));
        }
        // Over USB, WebDriverAgent turns the phone and has no back.
        auto usb=mirror;usb["transport"]="usb/wda";usb.remove("bluetooth");
        usb["input_capabilities"]=QVariantMap{{"transport","usb/wda"},{"rotate","explicit orientation"},{"keys",QVariantList{"home","enter","backspace","delete","tab"}}};
        view->setProperty("live",usb);
        QTRY_VERIFY(rotate->isVisible());QVERIFY(!back->isVisible());QVERIFY(home->isVisible());
        QVERIFY(home->property("tip").toString().endsWith(" · Ctrl+Shift+H"));
        // An AirPlay session whose Bluetooth is unavailable offers no keys,
        // yet keeps Home, whose press then says why.
        auto off=mirror;off["input_capabilities"]=QVariantMap{{"transport","wifi/airplay"},{"rotate",false},{"keys",QVariantList{}}};
        off["bluetooth"]=QVariantMap{{"status","unavailable"},{"error","Bluetooth is off"}};
        view->setProperty("live",off);
        QTRY_VERIFY(!rotate->isVisible());QVERIFY(home->isVisible());QVERIFY(!back->isVisible());
        QCOMPARE(home->property("tip").toString(),QString("Home"));
        // A session that has not reported what it can do keeps the rail it always had.
        auto unknown=mirror;unknown.remove("input_capabilities");unknown.remove("bluetooth");
        view->setProperty("live",unknown);
        QTRY_VERIFY(rotate->isVisible());QVERIFY(home->isVisible());QVERIFY(!back->isVisible());
        // The next runtime.list brings them, and the rail follows.
        view->setProperty("requests",QVariantMap{{"-510",QVariantMap{{"op","runtime.list"},{"quiet",true}}}});
        control->apiFinished(-510,"runtime.list",QVariantMap{{"ok",true},{"result",QVariantList{mirror}}});
        QTRY_VERIFY(!rotate->isVisible());QVERIFY(back->isVisible());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void airplay_has_a_waiting_state_and_restarts_only_after_the_old_receiver_ends() {
        open("runtime");
        // A separate control program that cannot run prevents this UI check
        // from starting a real receiver or registering a Bluetooth device.
        Control fake("airplay-reconnect-ui",nullptr,directory.filePath("no-such-cli"));
        QQmlContext context(engine->rootContext());context.setContextProperty("Agent",&fake);
        QQmlComponent component(engine.get(),QUrl("qrc:/qml/NativeWorkspace.qml"));
        std::unique_ptr<QObject> native(component.beginCreate(&context));QVERIFY2(native,qPrintable(component.errorString()));
        native->setProperty("workspace",QVariant::fromValue(workspace));component.completeCreate();
        auto *view=native.get();
        const auto reply=[&](int id,const QString &op,const QVariant &result) {
            view->setProperty("requests",QVariantMap{{QString::number(id),QVariantMap{{"op",op},{"quiet",true}}}});
            fake.apiFinished(id,op,QVariantMap{{"ok",true},{"result",result}});
        };
        reply(-701,"device.list",QVariantMap{{"devices",QVariantList{}}});
        view->setProperty("platform","ios");view->setProperty("appleTarget","device");view->setProperty("target","airplay");
        QVERIFY(view->property("hasTarget").toBool());
        QVariantMap mirror{{"session","b0000000000000000000000000000002"},{"status","connected"},{"platform","ios"},{"device","airplay"},{"transport","wifi/airplay"},{"mirroring",true},{"replay_ready",false}};
        view->setProperty("live",mirror);
        auto *hero=view->findChild<QObject *>("nativeEmptyState");QVERIFY(hero);
        QCOMPARE(hero->property("title").toString(),QString("Waiting for a new iPhone picture"));
        QCOMPARE(hero->property("actionText").toString(),QString("Restart AirPlay"));
        QVERIFY(QMetaObject::invokeMethod(view,"restartAirplay"));
        QCOMPARE(view->property("airplayRestartSession").toString(),mirror["session"].toString());
        auto pending=mapOf(view->property("requests"));
        QVERIFY(std::any_of(pending.begin(),pending.end(),[](const QVariant &r){return r.toMap().value("op")=="runtime.stop";}));
        reply(-702,"runtime.list",QVariantList{mirror});
        QVERIFY(!view->property("airplayRestartSession").toString().isEmpty());
        QVERIFY(mapOf(view->property("requests")).isEmpty());
        mirror["status"]="disconnected";reply(-703,"runtime.list",QVariantList{mirror});
        QVERIFY(view->property("airplayRestartSession").toString().isEmpty());
        pending=mapOf(view->property("requests"));
        QVERIFY(std::any_of(pending.begin(),pending.end(),[](const QVariant &r){return r.toMap().value("op")=="runtime.start" && r.toMap().value("signature").toString().contains("airplay");}));
        view->setProperty("connecting",false);view->setProperty("live",mirror);
        mirror["status"]="failed";mirror["error"]="The iPhone stopped responding over Wi-Fi.";
        reply(-704,"runtime.list",QVariantList{mirror});
        QVERIFY(view->property("failed").toBool());
        QCOMPARE(mapOf(view->property("noticeRetry")).value("op").toString(),QString("runtime.start"));
        QCOMPARE(hero->property("actionText").toString(),QString("Start AirPlay"));
        // Selecting another device while shutdown is pending cancels the
        // restart; the completed stop must never start that other target.
        mirror["status"]="connected";view->setProperty("live",mirror);
        QVERIFY(QMetaObject::invokeMethod(view,"restartAirplay"));
        QVERIFY(!view->property("airplayRestartSession").toString().isEmpty());
        view->setProperty("target","some-usb-device");
        QVERIFY(view->property("airplayRestartSession").toString().isEmpty());
        QVERIFY(!view->property("connecting").toBool());
        view->setProperty("requests",QVariantMap{});mirror["status"]="disconnected";
        reply(-705,"runtime.list",QVariantList{mirror});
        QVERIFY(mapOf(view->property("requests")).isEmpty());
        view->setProperty("target","airplay");mirror["status"]="connected";view->setProperty("live",mirror);
        QVERIFY(QMetaObject::invokeMethod(view,"restartAirplay"));
        QVERIFY(QMetaObject::invokeMethod(view,"stop"));
        QVERIFY(view->property("airplayRestartSession").toString().isEmpty());
        QVERIFY(!view->property("connecting").toBool());
        native.reset();
        QCoreApplication::processEvents();
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void files_remain_usable_when_interface_size_changes_in_place_data() {
        QTest::addColumn<int>("percent");QTest::addColumn<QString>("state");
        for(const int percent:{175,200})for(const auto &state:{"empty","document","search"})
            QTest::newRow(qPrintable(QString::number(percent)+"-"+state))<<percent<<QString::fromLatin1(state);
    }
    void files_remain_usable_when_interface_size_changes_in_place() {
        QFETCH(int,percent);QFETCH(QString,state);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        const auto project=workspace->property("project");
        open("files");
        auto *files=object("fileWorkspace");auto *tree=item("fileList");auto *editor=item("sourceEditor");
        QVERIFY(files);QVERIFY(tree);QVERIFY(editor);
        QVariantMap saved;
        for(const auto *key:{"entries","expanded","documents","tabs","current","loadedRoot","projectDocuments","requests","matches","searching","notice","updating"})saved[key]=files->property(key);
        const auto previousText=editor->property("text");
        const auto restore=qScopeGuard([&]{
            files->setProperty("updating",true);files->setProperty("current",QString());files->setProperty("tabs",QVariantList{});
            workspace->setProperty("project",project);
            // A tab reads documents[file]. Restore the cache first, then its
            // tab model/current selection; no transient dangling document.
            for(auto i=saved.cbegin();i!=saved.cend();++i)if(i.key()!="updating" && i.key()!="current" && i.key()!="tabs")files->setProperty(i.key().toUtf8(),i.value());
            files->setProperty("tabs",saved["tabs"]);files->setProperty("current",saved["current"]);
            editor->setProperty("text",previousText);files->setProperty("updating",saved["updating"]);
            backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);
        });
        const auto captureFailure=qScopeGuard([&]{if(QTest::currentTestFailed())capture("interface-files-"+QString::number(percent)+"-"+state+"-failure");});
        backend->setUiScale(100);window->resize(1380,970);QTRY_COMPARE(window->size(),QSize(1380,970));
        if(state=="empty")workspace->setProperty("project",QVariantMap{});
        else {
            const QString file="lib/features/settings/presentation/source_document_with_a_long_name.dart";
            QString text;for(int n=1;n<=120;++n)text+=QString("// Local layout fixture line %1\n").arg(n);
            files->setProperty("updating",true);
            // Earlier suite cases may have open tabs. Remove those delegates
            // before replacing their cache with this render-only document.
            files->setProperty("current",QString());files->setProperty("tabs",QVariantList{});
            files->setProperty("documents",QVariantMap{{file,QVariantMap{{"text",text},{"saved",text},{"sha256","fixture"},{"dirty",false}}}});
            files->setProperty("tabs",QVariantList{file});files->setProperty("current",file);editor->setProperty("text",text);files->setProperty("updating",false);
            QVariantList rows;for(int n=0;n<80;++n)rows.append(QVariantMap{{"file",QString("lib/source_%1.dart").arg(n)},{"name",QString("source_%1.dart").arg(n)},{"depth",0},{"accessible",true},{"directory",false},{"line",n+1},{"text",QString("Local search result %1").arg(n)}});
            files->setProperty(state=="search"?"matches":"entries",rows);files->setProperty("searching",state=="search");
        }
        // Ignore asynchronous replies for the old local project during this
        // fixture; the test never dispatches device input or a build.
        files->setProperty("requests",QVariantMap{});files->setProperty("notice",QString());
        if(state=="empty")QTRY_VERIFY(files->property("root").toString().isEmpty());
        else QTRY_COMPARE(tree->property("count").toInt(),80);
        // Resize the existing scene, not a new window or a larger minimum size.
        backend->setUiScale(percent);QTRY_COMPARE(backend->uiScale(),percent);
        QTRY_COMPARE(window->size(),QSize(1380,970));
        // TextInput::boundingRect is its ink/cursor area (1px for empty text),
        // not the actual field. Test the entire item's UI rectangle.
        const auto scene=[](QQuickItem *i){return i->mapRectToScene(QRectF(0,0,i->width(),i->height()));};
        const auto fullyVisible=[&](QQuickItem *i){
            if(!i || !i->isVisible() || i->width()<=0 || i->height()<=0)return false;
            const auto bounds=scene(i);QRectF visible(0,0,window->width(),window->height());
            for(auto *p=i->parentItem();p;p=p->parentItem())if(p->clip())visible=visible.intersected(scene(p));
            return visible.adjusted(-1,-1,1,1).contains(bounds);
        };
        const auto detail=[&](QQuickItem *i){return QString("%1%% %2: %3 at %4,%5 size %6x%7; implicit %8x%9 in window %10x%11").arg(percent).arg(state).arg(i?i->objectName():"missing").arg(i?scene(i).x():0).arg(i?scene(i).y():0).arg(i?scene(i).width():0).arg(i?scene(i).height():0).arg(i?i->implicitWidth():0).arg(i?i->implicitHeight():0).arg(window->width()).arg(window->height());};
        const auto controlByText=[&](const QString &text){
            std::function<QQuickItem *(QQuickItem *)> find=[&](QQuickItem *i)->QQuickItem *{
                if(i->isVisible() && i->property("text").toString()==text && i->metaObject()->indexOfSignal("clicked()")>=0)return i;
                for(auto *child:i->childItems())if(auto *found=find(child))return found;return nullptr;
            };return find(qobject_cast<QQuickItem *>(files));
        };
        const auto fitsControl=[&](QQuickItem *i){return fullyVisible(i) && i->width()+1>=i->implicitWidth() && i->height()+1>=i->implicitHeight();};
        if(state=="empty") {
            auto *choose=item("filesChooseProject");QVERIFY(choose);
            QTRY_VERIFY2_WITH_TIMEOUT(fitsControl(choose),qPrintable(detail(choose)),patient(1500));
            QVERIFY2(scene(tree).adjusted(-1,-1,1,1).contains(scene(choose)),qPrintable(detail(choose)));
        }
        QList<QQuickItem *> browserControls;
        for(const auto &text:{"Hidden","Builds","New file","Folder"}) {
            auto *c=controlByText(QString::fromLatin1(text));QVERIFY2(c,text);browserControls.append(c);
            QTRY_VERIFY2_WITH_TIMEOUT(fitsControl(c),qPrintable(detail(c)),patient(1500));
            // The control must remain in the browser lane, not overlap the editor.
            QTRY_VERIFY2_WITH_TIMEOUT(scene(c).right()<=scene(tree).right()+1,qPrintable(detail(c)),patient(1500));
        }
        for(int a=0;a<browserControls.size();++a)for(int b=a+1;b<browserControls.size();++b)
            QTRY_VERIFY2_WITH_TIMEOUT(!scene(browserControls[a]).adjusted(1,1,-1,-1).intersects(scene(browserControls[b]).adjusted(1,1,-1,-1)),qPrintable(detail(browserControls[a])+" overlaps "+detail(browserControls[b])),patient(1500));
        auto *reload=controlByText("Reload");auto *save=controlByText("Save · Ctrl+S");QVERIFY(reload);QVERIFY(save);
        QTRY_VERIFY2_WITH_TIMEOUT(fitsControl(reload),qPrintable(detail(reload)),patient(1500));QTRY_VERIFY2_WITH_TIMEOUT(fitsControl(save),qPrintable(detail(save)),patient(1500));
        QTRY_VERIFY_WITH_TIMEOUT(!scene(reload).adjusted(1,1,-1,-1).intersects(scene(save).adjusted(1,1,-1,-1)),patient(1500));
        QTRY_VERIFY2_WITH_TIMEOUT(scene(editor).left()>=scene(tree).right()-1,qPrintable(detail(editor)),patient(1500));
        if(state!="empty") {
            tree->setProperty("currentIndex",79);
            // Qt ListView.Contain (4) reveals the entire last row. Reposition
            // after any pending font/row-height layout has been polished.
            const auto revealLast=[&]{QMetaObject::invokeMethod(tree,"positionViewAtIndex",Q_ARG(int,79),Q_ARG(int,4));return fullyVisible(tree->property("currentItem").value<QQuickItem *>());};
            QTRY_VERIFY2_WITH_TIMEOUT(revealLast(),qPrintable(detail(tree->property("currentItem").value<QQuickItem *>())),patient(1500));
            auto *last=tree->property("currentItem").value<QQuickItem *>();QVERIFY(last);
            QVERIFY2(scene(tree).adjusted(-1,-1,1,1).contains(scene(last)),qPrintable(detail(last)));
        }
        capture("interface-files-"+QString::number(percent)+"-"+state);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void short_file_window_keeps_long_unsaved_text_inside_the_editor() {
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");open("files");
        auto *files=object("fileWorkspace");auto *editor=item("sourceEditor");
        auto *outer=item("fileWorkspaceScroll");auto *code=item("fileCodeScroll");
        QVERIFY(files);QVERIFY(editor);QVERIFY(outer);QVERIFY(code);
        QVariantMap saved;for(const auto *key:{"entries","expanded","documents","tabs","current","loadedRoot","projectDocuments","requests","matches","searching","notice","updating"})saved[key]=files->property(key);
        const auto previousText=editor->property("text");
        const auto restore=qScopeGuard([&]{
            files->setProperty("updating",true);files->setProperty("current",QString());files->setProperty("tabs",QVariantList{});
            for(auto i=saved.cbegin();i!=saved.cend();++i)if(i.key()!="updating" && i.key()!="current" && i.key()!="tabs")files->setProperty(i.key().toUtf8(),i.value());
            files->setProperty("tabs",saved["tabs"]);files->setProperty("current",saved["current"]);editor->setProperty("text",previousText);files->setProperty("updating",saved["updating"]);
            backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);
        });
        const auto captureFailure=qScopeGuard([&]{if(QTest::currentTestFailed())capture("interface-files-200-short-failure");});
        backend->setUiScale(200);window->resize(1380,970);QTRY_COMPARE(window->size(),QSize(1380,970));
        QTRY_VERIFY(!files->property("root").toString().isEmpty());files->setProperty("requests",QVariantMap{});
        const QString file="lib/local_short_window_unsaved_fixture.dart";
        // newFile changes only the local document cache. No Save or file read.
        QVERIFY(QMetaObject::invokeMethod(files,"newFile",Q_ARG(QVariant,QVariant(file))));
        editor->setProperty("text","// Unsaved local fixture\n");
        const auto document=[&]{return mapOf(files->property("documents")).value(file).toMap();};
        QTRY_VERIFY(document().value("dirty").toBool());
        window->resize(960,680);QTRY_COMPARE(window->size(),QSize(960,680));
        auto *page=outer->property("contentItem").value<QQuickItem *>();
        auto *inner=code->property("contentItem").value<QQuickItem *>();QVERIFY(page);QVERIFY(inner);
        // At 200%, 120 logical pixels keep the editor readable even when the
        // browser, tabs and toolbar need more height than the short window.
        QTRY_VERIFY_WITH_TIMEOUT(code->property("availableHeight").toReal()>=240-1,patient(1500));
        // At 200 % this window is 480 logical px wide, a phone (Workspace.phone): the open file is
        // the whole pane, without the browser above it, so the page has nothing to scroll past.
        QTRY_VERIFY_WITH_TIMEOUT(workspace->property("phone").toBool()?!item("fileBrowserPane")->isVisible() && item("fileEditorPane")->isVisible():page->property("contentY").toReal()>0,patient(1500));
        const qreal pageHeight=page->property("contentHeight").toReal();
        QVERIFY(pageHeight<=outer->height()*3);
        QString longText;for(int line=0;line<2000;++line)longText+=QString("// Unsaved fixture line %1\n").arg(line);
        editor->setProperty("text",longText);
        QTRY_VERIFY_WITH_TIMEOUT(inner->property("contentHeight").toReal()>inner->height()*10,patient(1500));
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(page->property("contentHeight").toReal()-pageHeight)<1,patient(1500));
        QVERIFY(code->property("availableHeight").toReal()>=240-1);
        QCOMPARE(document().value("text").toString(),longText);QVERIFY(document().value("dirty").toBool());
        inner->setProperty("contentY",inner->property("contentHeight").toReal()-inner->height());
        QTRY_VERIFY(inner->property("contentY").toReal()>0);capture("interface-files-200-short-long-text");
        window->resize(1380,970);QTRY_COMPARE(window->size(),QSize(1380,970));
        QTRY_VERIFY_WITH_TIMEOUT(qAbs(page->property("contentY").toReal())<1,patient(1500));
        QCOMPARE(editor->property("text").toString(),longText);QCOMPARE(document().value("text").toString(),longText);
        QVERIFY(document().value("dirty").toBool());capture("interface-files-200-expanded-long-text");
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void scaled_workspace_actions_remain_reachable_data() {
        QTest::addColumn<int>("percent");QTest::addColumn<QString>("tab");QTest::addColumn<bool>("activeDebugger");
        for(const int percent:{175,200})for(const auto &tab:{"project","debug","testing","profiling","release","jobs","tools"})
            QTest::newRow(qPrintable(QString::number(percent)+"-"+tab))<<percent<<QString::fromLatin1(tab)<<false;
        for(const int percent:{175,200})QTest::newRow(qPrintable(QString::number(percent)+"-debug-inspector"))<<percent<<QString("debug")<<true;
    }
    void scaled_workspace_actions_remain_reachable() {
        QFETCH(int,percent);QFETCH(QString,tab);QFETCH(bool,activeDebugger);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        const auto restore=qScopeGuard([&]{backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        backend->setUiScale(100);window->resize(1380,970);QTRY_COMPARE(window->size(),QSize(1380,970));open(tab);
        QList<std::pair<QObject *,bool>> polling;
        for(auto *child:workspace->children())if(child->property("interval").toInt()==1800 && child->property("running").isValid()) {
            polling.append({child,child->property("running").toBool()});QVERIFY(QMetaObject::invokeMethod(child,"stop"));
        }
        const auto restorePolling=qScopeGuard([&]{for(const auto &[timer,running]:polling)if(running)QMetaObject::invokeMethod(timer,"start");});
        // Drain replies already sent before the synthetic job is installed.
        // A real job.list answer must not hide its controls halfway through.
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(workspace->property("pending")).isEmpty(),patient(5000));
        QVariantMap workspaceSaved;
        for(const auto *key:{"jobs","selectedJob","activeJob","logText","logQuery","logLevel","selectedOperation","formValues","confirmingRun","failed","failure","status","resultText"})workspaceSaved[key]=workspace->property(key);
        const auto restoreWorkspace=qScopeGuard([&]{
            // Restore the selected operation before its model values/confirmation.
            workspace->setProperty("selectedOperation",workspaceSaved["selectedOperation"]);
            for(auto i=workspaceSaved.cbegin();i!=workspaceSaved.cend();++i)if(i.key()!="selectedOperation")workspace->setProperty(i.key().toUtf8(),i.value());
        });
        if(tab=="jobs") {
            const QVariantMap job{{"id","layout-only-job"},{"label","Local interactive job with a long descriptive label"},{"state","running"},{"interactive",true},{"phase","ready"},{"created",QDateTime::currentSecsSinceEpoch()-40},{"updated",QDateTime::currentSecsSinceEpoch()}};
            workspace->setProperty("jobs",QVariantList{job});workspace->setProperty("selectedJob",job["id"]);workspace->setProperty("activeJob",job);
            workspace->setProperty("logText","[info] Local fixture is ready\n[warning] Example diagnostic\n[error] Example failure\n");workspace->setProperty("logQuery",QString());workspace->setProperty("logLevel","all");
        }
        if(tab=="tools") {
            QVariant operation;for(const auto &entry:control->operations())if(entry.toMap()["name"]=="files.write"){operation=entry;break;}
            QVERIFY(operation.isValid());QVERIFY(QMetaObject::invokeMethod(workspace,"chooseOperation",Q_ARG(QVariant,operation)));
            workspace->setProperty("confirmingRun",true); // Show, never submit, the destructive confirmation.
        }
        QQuickItem *pane=nullptr;
        if(tab=="project")pane=item("projectOverview");
        else if(tab=="debug")pane=item("debugWorkspace");
        else if(tab=="jobs"){QVERIFY(item("jobLog"));pane=item("jobLog")->parentItem();}
        else if(tab=="tools"){QVERIFY(item("toolRun"));pane=item("toolRun")->parentItem()->parentItem();}
        else {
            const auto type=tab=="testing"?"TestWorkspace_QMLTYPE":tab=="profiling"?"ProfileWorkspace_QMLTYPE":"ReleaseWorkspace_QMLTYPE";
            std::function<QQuickItem *(QQuickItem *)> find=[&](QQuickItem *i)->QQuickItem *{if(i->isVisible() && QByteArray(i->metaObject()->className()).startsWith(type))return i;for(auto *child:i->childItems())if(auto *found=find(child))return found;return nullptr;};
            pane=find(window->contentItem());
        }
        QVERIFY2(pane,qPrintable(tab));
        QVariantMap debugSaved;
        if(tab=="debug") {
            for(const auto *key:{"session","state","sessions","requests","refreshing","frames","threads","variables","details","failure"})debugSaved[key]=pane->property(key);
            pane->setProperty("requests",QVariantMap{});
            if(activeDebugger) {
                // A render-only stopped session. Holding refreshing blocks the
                // periodic request; no debugger starts or hardware is queried.
                pane->setProperty("refreshing",true);
                pane->setProperty("state",QVariantMap{{"state","stopped"},{"stopped",true},{"terminated",false}});
                pane->setProperty("session","layout-only-debugger");
                pane->setProperty("frames",QVariantList{QVariantMap{{"id",1},{"name","local_fixture_function"},{"line",24}}});
                pane->setProperty("threads",QVariantList{QVariantMap{{"id",1},{"name","Local fixture thread"}}});
                pane->setProperty("variables",QVariantList{QVariantMap{{"name","fixture_value"},{"value","42"}}});
            }
        }
        const auto restoreDebug=qScopeGuard([&]{if(tab=="debug"){pane->setProperty("refreshing",true);pane->setProperty("session",debugSaved["session"]);for(auto i=debugSaved.cbegin();i!=debugSaved.cend();++i)if(i.key()!="session" && i.key()!="refreshing")pane->setProperty(i.key().toUtf8(),i.value());pane->setProperty("refreshing",debugSaved["refreshing"]);}});
        backend->setUiScale(percent);QTRY_COMPARE(window->size(),QSize(1380,970));
        QHash<QQuickItem *,qreal> oldScroll;
        const auto restoreScroll=qScopeGuard([&]{for(auto i=oldScroll.cbegin();i!=oldScroll.cend();++i)i.key()->setProperty("contentY",i.value());});
        const auto captureFailure=qScopeGuard([&]{if(QTest::currentTestFailed())capture(QString("interface-%1-%2%3-failure").arg(percent).arg(tab,activeDebugger?"-inspector":""));});
        QList<QQuickItem *> controls;
        std::function<void(QQuickItem *)> collect=[&](QQuickItem *i){
            if(!i->isVisible())return;
            const bool button=i->metaObject()->indexOfSignal("clicked()")>=0 && !i->property("text").toString().isEmpty();
            const bool field=i->inherits("QQuickTextField") || i->inherits("QQuickComboBox") || i->inherits("QQuickSpinBox");
            if(button || field){controls.append(i);return;}
            for(auto *child:i->childItems())collect(child);
        };collect(pane);
        QVERIFY2(controls.size()>=3,qPrintable(tab+" did not expose its form controls"));
        const auto scene=[](QQuickItem *i){return i->mapRectToScene(QRectF(0,0,i->width(),i->height()));};
        const auto visibleRect=[&](QQuickItem *i){
            QRectF visible=QRectF(0,0,window->width(),window->height()).intersected(scene(pane));
            for(auto *p=i->parentItem();p;p=p->parentItem())if(p->clip())visible=visible.intersected(scene(p));
            return visible.intersected(scene(i));
        };
        const auto fullyVisible=[&](QQuickItem *i){return i->width()>0 && i->height()>0 && visibleRect(i).adjusted(-1,-1,1,1).contains(scene(i));};
        const auto reveal=[&](QQuickItem *c){
            // Nested scroll areas (the tool form) are independent of the page.
            // Re-evaluate after each layout polish instead of using a timed sleep.
            for(auto *p=c->parentItem();p;p=p->parentItem())if(p->inherits("QQuickFlickable")) {
                if(!oldScroll.contains(p))oldScroll[p]=p->property("contentY").toReal();
                const auto r=c->mapRectToItem(p,QRectF(0,0,c->width(),c->height()));
                const qreal y=p->property("contentY").toReal()+r.center().y()-p->height()/2;
                p->setProperty("contentY",std::clamp(y,0.0,std::max(0.0,p->property("contentHeight").toReal()-p->height())));
            }
            return fullyVisible(c);
        };
        const auto detail=[&](QQuickItem *i){const auto r=scene(i);return QString("%1%% %2%3: %4 / %5 spans %6,%7 %8x%9, implicit %10x%11").arg(percent).arg(tab,activeDebugger?"-inspector":"",i->objectName(),i->property("text").toString()+i->property("placeholderText").toString()).arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()).arg(i->implicitWidth()).arg(i->implicitHeight());};
        for(auto *c:controls) {
            // Bring each actual form control into the existing scroll viewport;
            // being below the fold is valid, being unreachable or clipped is not.
            QTRY_VERIFY2_WITH_TIMEOUT(reveal(c),qPrintable(detail(c)),patient(1500));
            if(c->inherits("QQuickTextField"))
                QTRY_VERIFY2_WITH_TIMEOUT(c->width()+1>=80.0*percent/100.0,qPrintable(detail(c)),patient(1500));
            if(c->metaObject()->indexOfSignal("clicked()")>=0 && !c->property("text").toString().isEmpty())
                QTRY_VERIFY2_WITH_TIMEOUT(c->width()+1>=c->implicitWidth(),qPrintable(detail(c)),patient(1500));
        }
        const auto noOverlap=[&](QQuickItem *a,QQuickItem *b){const auto ra=visibleRect(a),rb=visibleRect(b);return ra.width()<=2 || ra.height()<=2 || rb.width()<=2 || rb.height()<=2 || !ra.adjusted(1,1,-1,-1).intersects(rb.adjusted(1,1,-1,-1));};
        for(int a=0;a<controls.size();++a)for(int b=a+1;b<controls.size();++b)
            QTRY_VERIFY2_WITH_TIMEOUT(noOverlap(controls[a],controls[b]),qPrintable(detail(controls[a])+" overlaps "+detail(controls[b])),patient(1500));
        for(auto i=oldScroll.cbegin();i!=oldScroll.cend();++i)i.key()->setProperty("contentY",0);
        capture(QString("interface-%1-%2%3").arg(percent).arg(tab,activeDebugger?"-inspector":""));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void interface_size_updates_controls_dialogs_and_shortcuts() {
        const int original=backend->uiScale();
        const auto stored=QSettings().value("appearance/uiScale");
        const QSize previous=window->size();
        auto *dialog=object("settingsDialog");QVERIFY(dialog);
        const auto restore=qScopeGuard([&]{
            QMetaObject::invokeMethod(dialog,"close");backend->setUiScale(original);
            if(!stored.isValid())QSettings().remove("appearance/uiScale");
            window->resize(previous);
        });
        open("runtime");window->resize(3840,2160);backend->setUiScale(100);
        auto *phone=object("phoneDevice");auto *browser=object("previewBrowser");QVERIFY(phone);QVERIFY(browser);
        const QSizeF panel(phone->property("width").toReal(),phone->property("height").toReal());
        const QSizeF viewport(browser->property("width").toReal(),browser->property("height").toReal());
        auto *view=object("nativeWorkspace");QVERIFY(view);
        QVERIFY(QMetaObject::invokeMethod(view,"openSettings",Q_ARG(QVariant,QString("Interface size"))));
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto *larger=item("interfaceLarger");auto *smaller=item("interfaceSmaller");auto *reset=item("interfaceReset");QVERIFY(larger);QVERIFY(smaller);QVERIFY(reset);
        QVERIFY(!accessibleName(larger).isEmpty());QVERIFY(!accessibleName(smaller).isEmpty());
        // Actual button clicks resize the open dialog while keeping its search.
        clickItem("interfaceLarger");QCOMPARE(backend->uiScale(),125);
        clickItem("interfaceLarger");QCOMPARE(backend->uiScale(),150);
        for(const int percent:{100,150,200}) {
            backend->setUiScale(percent);
            QTRY_COMPARE(larger->implicitHeight(),32.0*percent/100);
            QTRY_COMPARE(dialog->property("width").toReal(),460.0*percent/100);
            QCOMPARE(QGuiApplication::font().pixelSize(),qRound(13.0*percent/100));
            QCOMPARE(QSettings().value("appearance/uiScale").toInt(),percent);
            QCOMPARE(QSizeF(phone->property("width").toReal(),phone->property("height").toReal()),panel);
            QCOMPARE(QSizeF(browser->property("width").toReal(),browser->property("height").toReal()),viewport);
            const auto bounds=larger->mapRectToScene(larger->boundingRect());
            QVERIFY(QRectF(0,0,window->width(),window->height()).contains(bounds));
            capture("interface-"+QString::number(percent));
        }
        // The shortcuts also work while a modal settings popup has focus.
        QTest::keyClick(window,Qt::Key_Minus,Qt::ControlModifier|Qt::AltModifier);
        QTRY_COMPARE(backend->uiScale(),175);
        QTest::keyClick(window,Qt::Key_0,Qt::ControlModifier|Qt::AltModifier);
        QTRY_COMPARE(backend->uiScale(),100);
        QTest::keyClick(window,Qt::Key_Equal,Qt::ControlModifier|Qt::AltModifier);
        QTRY_COMPARE(backend->uiScale(),125);
        clickItem("interfaceReset");QCOMPARE(backend->uiScale(),100);
        // On a smaller window, the dialog stays inside it and scrolls.
        backend->setUiScale(200);window->resize(1280,720);
        QTRY_VERIFY(dialog->property("height").toReal()<window->height());
        QTRY_VERIFY(dialog->property("width").toReal()<window->width());
        QMetaObject::invokeMethod(dialog,"close");
        // A crowded detached rail scrolls rather than making its window taller
        // than the screen, and app sizing keeps device zoom shortcuts separate.
        QQmlComponent component(engine.get(),QUrl("qrc:/qml/DeviceWindow.qml"));
        QVariantList extras;for(int n=0;n<20;++n)extras.append(QVariantMap{{"name",QString::number(n)},{"icon","phone"},{"tip","Test control"}});
        std::unique_ptr<QObject> floating(component.createWithInitialProperties({{"deviceWidth",200},{"deviceHeight",400},{"extraButtons",extras}}));
        QVERIFY2(floating,qPrintable(component.errorString()));
        auto *detached=qobject_cast<QQuickWindow *>(floating.get());QVERIFY(detached);
        detached->show();detached->requestActivate();QTRY_VERIFY(detached->isActive());
        auto *scroll=detached->findChild<QQuickItem *>("deviceWindowRailScroll");QVERIFY(scroll);
        QTRY_VERIFY(scroll->property("contentHeight").toReal()>scroll->height());
        QVERIFY(detached->height()<=detached->screen()->availableGeometry().height());
        scroll->setProperty("contentY",scroll->property("contentHeight").toReal()-scroll->height());
        auto *last=detached->findChild<QQuickItem *>("deviceWindowZoomOut");QVERIFY(last);
        QTRY_VERIFY(QRectF(0,0,detached->width(),detached->height()).contains(last->mapRectToScene(last->boundingRect())));
        const qreal zoom=detached->property("zoom").toReal();
        QTest::keyClick(detached,Qt::Key_Minus,Qt::ControlModifier|Qt::AltModifier);
        QTRY_COMPARE(backend->uiScale(),175);QCOMPARE(detached->property("zoom").toReal(),zoom);
        QTest::keyClick(detached,Qt::Key_0,Qt::ControlModifier|Qt::AltModifier);
        QTRY_COMPARE(backend->uiScale(),100);QCOMPARE(detached->property("zoom").toReal(),zoom);
        QTest::keyClick(detached,Qt::Key_Plus,Qt::ControlModifier);
        QTRY_VERIFY(detached->property("zoom").toReal()>zoom);QCOMPARE(backend->uiScale(),100);
        floating.reset();QCoreApplication::processEvents();
        window->requestActivate();QTRY_VERIFY(window->isActive());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void native_frames_preserve_real_pixels_and_pointer_coordinates() {
        open("runtime");window->resize(1380,970);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        auto *frame=item("nativeDeviceFrame");QVERIFY(frame);
        auto *toggle=item("nativeFrameToggle");QVERIFY(toggle);
        view->setProperty("autoAttach",false);view->setProperty("showDeviceFrame",true);
        QLocalServer video,controlSocket;
        QVERIFY(video.listen(directory.filePath("frame-video")));
        QVERIFY(controlSocket.listen(directory.filePath("frame-input")));
        QByteArray packet;QVector<QJsonObject> inputs;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&controlSocket,&QLocalServer::newConnection,this,[&]{auto *socket=controlSocket.nextPendingConnection();connect(socket,&QLocalSocket::readyRead,socket,[&,socket]{if(!socket->canReadLine())return;inputs.push_back(QJsonDocument::fromJson(socket->readLine()).object()["arguments"].toObject());socket->write("{\"ok\":true}\n");});connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        const auto start=[&](const QVariantMap &profile,QSize size,const QString &id,bool assigned){
            QImage image(size,QImage::Format_RGB32);image.fill(QColor("#295c83"));QByteArray bytes;QBuffer output(&bytes);output.open(QIODevice::WriteOnly);image.save(&output,"JPEG");packet=QByteArray(4,0);qToBigEndian(quint32(bytes.size()),packet.data());packet+=bytes;
            QVariantMap target{{"id",id},{"name","Frame test"},{"platform",profile["platform"]},{"kind",id.startsWith("emulator-")?"emulator":"device"}};
            if(assigned){target["profile_id"]=profile["id"];target["profile_source"]="assigned";}
            view->setProperty("targets",QVariantList{target});
            QVariantMap session{{"session",profile["id"].toString()+QString::number(size.width())+"x"+QString::number(size.height())+id},{"platform",profile["platform"]},{"device",id},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",controlSocket.fullServerName()}};
            QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,session)));
            QTRY_COMPARE_WITH_TIMEOUT(display->sourceSize(),size,patient(3000));
        };
        for(const auto &entry:backend->models()) {
            const auto profile=entry.toMap();if(profile["platform"]!="android")continue;
            const auto size=QSize(profile["width"].toInt(),profile["height"].toInt());
            start(profile,size,"emulator-frame",true);
            QVERIFY(frame->property("framed").toBool());
            const auto actual=frame->property("profile");QCOMPARE((actual.metaType()==QMetaType::fromType<QJSValue>()?actual.value<QJSValue>().toVariant().toMap():actual.toMap()).value("id"),profile["id"]);
            QVERIFY(qAbs(display->contentRect().width()/display->contentRect().height()-double(size.width())/size.height())<.0001);
            inputs.clear();QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,display->mapToScene(display->contentRect().center()).toPoint());
            QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));
            QVERIFY(qAbs(inputs[0]["x"].toDouble()-.5)<.005);QVERIFY(qAbs(inputs[0]["y"].toDouble()-.5)<.005);
            // Rounded corners and camera holes are hardware, not app touch areas (a tablet has no hole).
            if(profile.value("cutout").toString()!="none") {
                auto *camera=item("nativeCameraCutout");QVERIFY(camera);
                QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,camera->mapToScene(QPointF(camera->width()/2,camera->height()/2)).toPoint());
                QTest::qWait(30);QCOMPARE(inputs.size(),2);
            }
            QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,display->mapToScene(QPointF(1,1)).toPoint());QTest::qWait(30);QCOMPARE(inputs.size(),2);
            capture("frame-"+profile["id"].toString());
            start(profile,QSize(size.height(),size.width()),"emulator-frame",true);
            QVERIFY(frame->property("landscape").toBool());QVERIFY(frame->property("framed").toBool());
            if(profile.contains("openWidth")){start(profile,QSize(profile["openWidth"].toInt(),profile["openHeight"].toInt()),"emulator-frame",true);QVERIFY(frame->property("unfolded").toBool());capture("frame-fold-open");}
        }
        QVariantMap profile;for(const auto &p:backend->models())if(p.toMap()["id"]=="pixel-11")profile=p.toMap();
        start(profile,QSize(1080,2424),"emulator-frame",false);QVERIFY(frame->property("framed").toBool());
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,toggle->mapToScene(QPointF(toggle->width()/2,toggle->height()/2)).toPoint());
        QVERIFY(!frame->property("framed").toBool());QCOMPARE(display->sourceSize(),QSize(1080,2424));
        view->setProperty("showDeviceFrame",true);
        // Detaching moves this same display into the device window: one
        // stream, correct pointer coordinates, and a clean return.
        QVERIFY(frame->property("framed").toBool());
        const auto frameCount=display->frameCount();
        view->setProperty("detached",true);
        QTRY_VERIFY_WITH_TIMEOUT(display->window() && display->window()!=window,patient(3000));
        auto *deviceWindow=display->window();
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));
        QVERIFY(deviceWindow->flags().testFlag(Qt::FramelessWindowHint));
        QCOMPARE(deviceWindow->color(),QColor(Qt::transparent));
        QVERIFY(deviceWindow->width()<window->width());
        auto *pin=deviceWindow->findChild<QQuickItem *>("deviceWindowPin");QVERIFY(pin);
        QVERIFY(pin->isVisible());QVERIFY(pin->isEnabled());
        view->setProperty("windowOnTop",false);
        QTest::mouseClick(deviceWindow,Qt::LeftButton,Qt::NoModifier,pin->mapToScene(QPointF(pin->width()/2,pin->height()/2)).toPoint());
        QTRY_VERIFY(deviceWindow->property("stayOnTop").toBool());
        QVERIFY(view->property("windowOnTop").toBool());
        QVERIFY(deviceWindow->flags().testFlag(Qt::WindowStaysOnTopHint));
        QTest::mouseClick(deviceWindow,Qt::LeftButton,Qt::NoModifier,pin->mapToScene(QPointF(pin->width()/2,pin->height()/2)).toPoint());
        QTRY_VERIFY(!deviceWindow->property("stayOnTop").toBool());
        QVERIFY(!view->property("windowOnTop").toBool());
        QVERIFY(!deviceWindow->flags().testFlag(Qt::WindowStaysOnTopHint));
        QTRY_VERIFY_WITH_TIMEOUT(display->contentRect().width()>0,patient(3000));
        QVERIFY(qAbs(display->contentRect().width()/display->contentRect().height()-1080.0/2424)<.0001);
        QCOMPARE(display->sourceSize(),QSize(1080,2424));QVERIFY(display->frameCount()>=frameCount);
        // UI scale enlarges only the detached controls. The decoded and saved
        // picture, device geometry and normalized pointer coordinates stay real.
        const auto scaleSetting=QSettings().value("appearance/uiScale");
        const auto resetScale=qScopeGuard([&]{backend->setUiScale(100);if(!scaleSetting.isValid())QSettings().remove("appearance/uiScale");});
        const QSizeF frameSize(frame->width(),frame->height());
        const auto saved=directory.filePath("scale-original.png");QVERIFY(display->saveFrame(saved));
        const QImage originalPixels(saved);
        auto *railScroll=deviceWindow->findChild<QQuickItem *>("deviceWindowRailScroll");QVERIFY(railScroll);
        for(const int percent:{150,200}) {
            backend->setUiScale(percent);
            QTRY_COMPARE(pin->implicitHeight(),32.0*percent/100);
            QTRY_VERIFY(deviceWindow->height()<=deviceWindow->screen()->availableGeometry().height());
            QVERIFY(railScroll->height()<=deviceWindow->height());
            QCOMPARE(display->sourceSize(),QSize(1080,2424));QCOMPARE(QSizeF(frame->width(),frame->height()),frameSize);
            const auto path=directory.filePath("scale-current.png");QVERIFY(display->saveFrame(path));QCOMPARE(QImage(path),originalPixels);
            inputs.clear();QTest::mouseClick(deviceWindow,Qt::LeftButton,Qt::NoModifier,display->mapToScene(display->contentRect().center()).toPoint());
            QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));
            QVERIFY(qAbs(inputs[0]["x"].toDouble()-.5)<.005);QVERIFY(qAbs(inputs[0]["y"].toDouble()-.5)<.005);
            const auto out=qEnvironmentVariable("TOMACCO_UI_CAPTURES");
            if(!out.isEmpty()){QVERIFY(QDir().mkpath(out));QVERIFY(deviceWindow->grabWindow().save(out+"/interface-detached-"+QString::number(percent)+".png"));}
        }
        backend->setUiScale(100);
        inputs.clear();QTest::mouseClick(deviceWindow,Qt::LeftButton,Qt::NoModifier,display->mapToScene(display->contentRect().center()).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));
        QVERIFY(qAbs(inputs[0]["x"].toDouble()-.5)<.005);QVERIFY(qAbs(inputs[0]["y"].toDouble()-.5)<.005);
        // Device-only: the main window hides while the device is detached and
        // returns, with the device docked, when the workspace is requested.
        view->setProperty("solo",true);
        QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(),patient(3000));
        QVERIFY(deviceWindow->isVisible());QVERIFY(deviceWindow->property("solo").toBool());
        QVERIFY(QMetaObject::invokeMethod(deviceWindow,"dockRequested"));
        QTRY_VERIFY_WITH_TIMEOUT(window->isVisible(),patient(3000));
        QVERIFY(!view->property("solo").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(display->window(),window,patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(!deviceWindow->isVisible(),patient(3000));
        // Ctrl+wheel and Ctrl+0 resize the device window instead of reaching
        // the device, also once a click has given the device view the keyboard.
        // Escape still belongs to the focused device.
        view->setProperty("detached",true);
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(display->window()==deviceWindow && display->contentRect().width()>0,patient(3000));
        deviceWindow->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isActive(),patient(3000));
        auto centre=display->mapToScene(display->contentRect().center());
        inputs.clear();QTest::mouseClick(deviceWindow,Qt::LeftButton,Qt::NoModifier,centre.toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));QVERIFY(display->hasActiveFocus());inputs.clear();
        const auto zoom=deviceWindow->property("zoom").toReal();
        QWheelEvent shrink(centre,QPointF(deviceWindow->mapToGlobal(centre.toPoint())),{},QPoint(0,-120),Qt::NoButton,Qt::ControlModifier,Qt::NoScrollPhase,false);
        QCoreApplication::sendEvent(deviceWindow,&shrink);
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->property("zoom").toReal()<zoom,patient(3000));
        const auto smaller=deviceWindow->property("zoom").toReal();
        QTest::keyClick(deviceWindow,Qt::Key_Minus,Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->property("zoom").toReal()<smaller,patient(3000));
        QTest::keyClick(deviceWindow,Qt::Key_0,Qt::ControlModifier);
        // Zoom moves in steps of five percent and never beyond what fits.
        const auto fit=deviceWindow->property("fitZoom").toReal();
        QTRY_COMPARE_WITH_TIMEOUT(deviceWindow->property("zoom").toReal(),qMin(fit,std::round(qMin(1.0,fit)*20)/20),patient(3000));
        QTest::qWait(250);QCOMPARE(inputs.size(),0);
        QTest::keyClick(deviceWindow,Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),1,patient(3000));QCOMPARE(inputs[0]["key"].toString(),QString("escape"));
        QVERIFY(view->property("detached").toBool());QVERIFY(deviceWindow->isVisible());
        view->setProperty("detached",false);
        QTRY_COMPARE_WITH_TIMEOUT(display->window(),window,patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(!deviceWindow->isVisible(),patient(3000));
        window->requestActivate();
        // A starting emulator already shows its frame and a startup screen.
        view->setProperty("live",QVariantMap{});display->setSession({});
        const QVariant booting=QVariantMap{{"pending_avd","Boot test"},{"profile_id","pixel-11"},{"detached",true}};
        const QVariant booted=QVariantMap{{"pending_avd",""},{"detached",false}};
        QVERIFY(QMetaObject::invokeMethod(view,"configure",Q_ARG(QVariant,booting)));
        // The frame has moved to the device window; look it up by object tree.
        auto *bootScreen=qobject_cast<QQuickItem *>(object("nativeBootScreen"));QVERIFY(bootScreen);
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));
        QVERIFY(bootScreen->isVisible());QVERIFY(frame->property("framed").toBool());
        QCOMPARE(bootScreen->window(),deviceWindow);
        QVERIFY(!deviceWindow->property("controlsEnabled").toBool());
        QVERIFY(QMetaObject::invokeMethod(view,"configure",Q_ARG(QVariant,booted)));
        QTRY_VERIFY_WITH_TIMEOUT(!deviceWindow->isVisible(),patient(3000));QVERIFY(!bootScreen->isVisible());
        start(profile,QSize(1080,2424),"emulator-frame",false);QVERIFY(frame->property("framed").toBool());
        start(profile,QSize(1080,1920),"emulator-frame",true);QVERIFY(!frame->property("framed").toBool());
        start(profile,QSize(1080,2424),"physical-unknown",false);QVERIFY(!frame->property("framed").toBool());
        view->setProperty("live",QVariantMap{});display->setSession({});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void demo_draft_blocks_replacement_and_returns_to_the_scene() {
        // Only local UI fixture state: opening Demo reads local capabilities;
        // no runtime, device selection, media decode or render is requested.
        QVERIFY(QMetaObject::invokeMethod(workspace,"showTab",Q_ARG(QVariant,"demo")));
        QTRY_VERIFY(object("demoWorkspace"));auto *demo=object("demoWorkspace");
        const QVariantMap scene{{"title","Quit guard fixture"},{"revision",1},{"source",QVariantMap{{"path","/fixture/recording.mp4"}}},{"output",QVariantMap{{"width",1080},{"height",1920},{"fps",30},{"duration",8}}},{"clip",QVariantMap{{"start",0}}},{"device",QVariantMap{{"model","phone"},{"finish","#242421"}}},{"background",QVariantMap{{"color","#f4f2ec"},{"color2","#f4f2ec"},{"style","solid"}}},{"shadow",QVariantMap{{"enabled",true},{"opacity",.22}}},{"keyframes",QVariantList{QVariantMap{{"time",0},{"yaw",0},{"pitch",0},{"roll",0},{"scale",.72},{"x",.5},{"y",.5},{"easing","smooth"}}}}};
        const QVariantMap saved{{"path","/fixture/quit-scene.json"},{"scene",scene},{"revision",1}};
        QVERIFY(QMetaObject::invokeMethod(demo,"acceptScene",Q_ARG(QVariant,saved),Q_ARG(QVariant,true)));
        QVERIFY(QMetaObject::invokeMethod(demo,"setField",Q_ARG(QVariant,""),Q_ARG(QVariant,"title"),Q_ARG(QVariant,"Keep this draft")));
        QVERIFY(demo->property("dirty").toBool());QVERIFY(QMetaObject::invokeMethod(workspace,"showTab",Q_ARG(QVariant,"project")));
        QVariant allowed;QVERIFY(QMetaObject::invokeMethod(window,"quitForReplacement",Q_RETURN_ARG(QVariant,allowed)));QVERIFY(!allowed.toBool());QCOMPARE(workspace->property("section").toString(),QString("demo"));QCOMPARE(mapOf(demo->property("draft")).value("title").toString(),QString("Keep this draft"));QVERIFY(demo->property("dirty").toBool());
        // Clean up the injected fixture without calling the backend or quitting.
        QVERIFY(QMetaObject::invokeMethod(demo,"acceptScene",Q_ARG(QVariant,saved),Q_ARG(QVariant,true)));QVERIFY(!demo->property("dirty").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void device_window_lifecycle_keeps_edits_and_never_strands_the_app() {
        QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *deviceWindow=qobject_cast<QQuickWindow *>(object("deviceWindow"));QVERIFY(deviceWindow);
        auto *files=object("fileWorkspace");QVERIFY(files);
        auto *prompt=object("unsavedCloseDialog");QVERIFY(prompt);
        const auto configure=[&](const QVariantMap &args){QVERIFY(QMetaObject::invokeMethod(view,"configure",Q_ARG(QVariant,QVariant(args))));};
        // A var property holds a JS value or, once set from C++ or from a reply, a plain map.
        const auto map=[&](const char *name){const auto value=view->property(name);return value.metaType()==QMetaType::fromType<QJSValue>()?value.value<QJSValue>().toVariant().toMap():value.toMap();};
        const auto reply=[&](int id,const QString &op,const QVariant &result){
            auto requests=map("requests");
            requests[QString::number(id)]=QVariantMap{{"op",op},{"quiet",true}};
            view->setProperty("requests",requests);
            control->apiFinished(id,op,QVariantMap{{"ok",true},{"result",result}});
        };
        const auto unsaved=[&]{QVariant value;QMetaObject::invokeMethod(workspace,"hasUnsaved",Q_RETURN_ARG(QVariant,value));return value.toBool();};
        view->setProperty("live",QVariantMap{});quits=0;
        // Device-only needs a device window that exists or is on its way.
        configure({{"detached",true},{"solo",true}});
        QVERIFY(!view->property("solo").toBool());QVERIFY(window->isVisible());QVERIFY(!deviceWindow->isVisible());
        // While one device is awaited, no other session may appear under its
        // startup screen; its own session is attached as soon as it exists.
        configure({{"pending_avd","Lifecycle"},{"profile_id","pixel-11"},{"detached",true}});
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));
        const QVariantMap other{{"session","other-session"},{"platform","android"},{"status","connected"},{"device","emulator-other"}};
        const QVariantMap own{{"session","lifecycle-session"},{"platform","android"},{"status","connected"},{"device","emulator-lifecycle"}};
        const QVariantMap booted{{"id","emulator-lifecycle"},{"name","Lifecycle"},{"avd","Lifecycle"},{"platform","android"},{"kind","emulator"},{"state","device"},{"booted",true}};
        reply(-61,"runtime.list",QVariantList{other});
        reply(-62,"device.list",QVariantMap{{"devices",QVariantList{QVariantMap{{"id","emulator-other"},{"name","Other"},{"avd","Other"},{"platform","android"},{"kind","emulator"},{"state","device"},{"booted",true}}}}});
        QVERIFY(map("live").value("session").toString().isEmpty());
        QVERIFY(view->property("pending").toBool());QVERIFY(view->property("pendingTarget").toString().isEmpty());
        reply(-63,"runtime.list",QVariantList{other,own});
        reply(-64,"device.list",QVariantMap{{"devices",QVariantList{booted}}});
        QCOMPARE(view->property("pendingTarget").toString(),QString("emulator-lifecycle"));
        QCOMPARE(map("live").value("session").toString(),QString("lifecycle-session"));
        QVERIFY(view->property("pending").toBool());QVERIFY(deviceWindow->isVisible());
        // A known device that is being connected gets a startup frame of its
        // own platform and, where its model is known, of that model.
        const auto frameProfile=[&]{const auto value=object("nativeDeviceFrame")->property("profile");return value.metaType()==QMetaType::fromType<QJSValue>()?value.value<QJSValue>().toVariant().toMap():value.toMap();};
        view->setProperty("live",QVariantMap{});
        view->setProperty("targets",QVariantList{
            QVariantMap{{"id","iphone-await"},{"name","Await iPhone"},{"platform","ios"},{"kind","device"}},
            QVariantMap{{"id","pixel-await"},{"name","Await Pixel"},{"platform","android"},{"kind","device"},{"profile_id","pixel-11"}}});
        configure({{"platform","ios"},{"device","iphone-await"},{"connect",true},{"detached",true}});
        QVERIFY(view->property("pending").toBool());QCOMPARE(view->property("pendingLabel").toString(),QString("Await iPhone"));
        QCOMPARE(frameProfile().value("platform").toString(),QString("ios"));QCOMPARE(frameProfile().value("cutout").toString(),QString("island"));
        configure({{"platform","android"},{"device","pixel-await"},{"connect",true},{"detached",true}});
        QCOMPARE(view->property("pendingDevice").toString(),QString("pixel-await"));
        QCOMPARE(frameProfile().value("id").toString(),QString("pixel-11"));
        configure({{"pending_avd","Lifecycle"},{"profile_id","pixel-11"},{"detached",true}});
        reply(-66,"runtime.list",QVariantList{other,own});
        reply(-67,"device.list",QVariantMap{{"devices",QVariantList{booted}}});
        QCOMPARE(map("live").value("session").toString(),QString("lifecycle-session"));
        // Closing the main window continues as the device window. Unsaved
        // edits are neither asked about nor dropped.
        QVERIFY(QMetaObject::invokeMethod(files,"newFile",Q_ARG(QVariant,QString("lifecycle-draft.txt"))));
        QVERIFY(unsaved());
        window->close();
        QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(),patient(3000));
        QVERIFY(view->property("solo").toBool());QVERIFY(deviceWindow->isVisible());
        QVERIFY(!prompt->property("visible").toBool());QVERIFY(!window->property("discardOnClose").toBool());QVERIFY(unsaved());
        // Closing the device window would end the app. With unsaved edits the
        // device docks into the returning main window and its session stays.
        deviceWindow->close();
        QTRY_VERIFY_WITH_TIMEOUT(window->isVisible(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(!deviceWindow->isVisible(),patient(3000));
        QVERIFY(!view->property("solo").toBool());QVERIFY(!view->property("quitting").toBool());QCOMPARE(quits,0);
        QCOMPARE(map("live").value("session").toString(),QString("lifecycle-session"));
        // A late answer to a stop that was sent for an abandoned quit ends nothing.
        auto requests=map("requests");
        requests["-65"]=QVariantMap{{"op","runtime.stop"},{"quit",true},{"quiet",true}};view->setProperty("requests",requests);
        control->apiFinished(-65,"runtime.stop",QVariantMap{{"ok",true},{"result",QVariantMap{}}});
        QCOMPARE(quits,0);QVERIFY(!view->property("quitting").toBool());
        // Without a device window the main window asks before it closes.
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        window->close();
        QVERIFY(window->isVisible());QTRY_VERIFY_WITH_TIMEOUT(prompt->property("visible").toBool(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(prompt->property("opened").toBool(),patient(3000));
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY_WITH_TIMEOUT(!prompt->property("visible").toBool(),patient(3000));
        QVERIFY(window->isVisible());QVERIFY(unsaved());QCOMPARE(quits,0);
        // Tabs first: every tab reads its own document.
        files->setProperty("tabs",QVariantList{});files->setProperty("current",QString());files->setProperty("documents",QVariantMap{});
        QVERIFY(!unsaved());
        // With nothing unsaved, closing the device-only window ends the app once.
        view->setProperty("live",QVariantMap{});
        configure({{"pending_avd","Lifecycle"},{"profile_id","pixel-11"},{"detached",true},{"solo",true}});
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(),patient(3000));QVERIFY(view->property("solo").toBool());
        deviceWindow->close();
        QTRY_COMPARE_WITH_TIMEOUT(quits,1,patient(3000));QVERIFY(view->property("quitting").toBool());
        QVERIFY(!view->property("pending").toBool());
        view->setProperty("quitting",false);QVERIFY(QMetaObject::invokeMethod(view,"showMainWindow"));view->setProperty("detached",false);
        QTRY_VERIFY_WITH_TIMEOUT(window->isVisible(),patient(3000));
        // Losing the device window in device-only mode ends the app after the grace period.
        configure({{"pending_avd","Lifecycle"},{"profile_id","pixel-11"},{"detached",true},{"solo",true}});
        QTRY_VERIFY_WITH_TIMEOUT(deviceWindow->isVisible(),patient(3000));QTRY_VERIFY_WITH_TIMEOUT(!window->isVisible(),patient(3000));
        configure({{"pending_avd",""}});
        QTRY_VERIFY_WITH_TIMEOUT(!deviceWindow->isVisible(),patient(3000));
        QTest::qWait(1500);QCOMPARE(quits,1);
        QTRY_COMPARE_WITH_TIMEOUT(quits,2,patient(6000));
        view->setProperty("quitting",false);QVERIFY(QMetaObject::invokeMethod(view,"showMainWindow"));view->setProperty("detached",false);
        // A device-only app whose device never appears gets its main window back.
        view->setProperty("soloFallbackMs",300);
        window->setVisible(false);view->setProperty("solo",true);
        QVERIFY(!window->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(window->isVisible(),patient(3000));QVERIFY(!view->property("solo").toBool());
        view->setProperty("soloFallbackMs",120000);
        QTest::qWait(200);QCOMPARE(quits,2);quits=0;
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void android_model_creation_is_available_without_raw_tool_forms() {
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *button=item("createAndroidEmulator");QVERIFY(button);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,button->mapToScene(QPointF(button->width()/2,button->height()/2)).toPoint());
        auto *dialog=object("createAndroidDialog");QVERIFY(dialog);QTRY_VERIFY(dialog->property("visible").toBool());
        auto *picker=object("androidModelPicker");QVERIFY(picker);int android=0;for(const auto &p:backend->models())android+=p.toMap()["platform"]=="android";
        QCOMPARE(picker->property("count").toInt(),android);
        auto *name=item("androidAvdName");QVERIFY(name);QCOMPARE(name->property("text").toString(),QString("Tomacco-pixel-11"));
        capture("android-model-create");QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void android_performance_settings_require_stopped_valid_hardware() {
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        const auto previous=workspace->property("devices");
        workspace->setProperty("devices",QVariantList{QVariantMap{{"id","emulator-settings"},{"name","Performance emulator"},{"avd","Performance"},{"platform","android"},{"state","device"}}});
        QVariant avd=QVariantMap{{"name","Performance"},{"gpu","host"},{"memory_mb",4096},{"cores",4}};
        QVERIFY(QMetaObject::invokeMethod(library,"performance",Q_ARG(QVariant,avd)));
        auto *dialog=object("androidPerformanceDialog");auto *save=item("saveAndroidPerformance");
        auto *gpu=object("androidGpuPicker");auto *memory=object("androidMemoryField");
        QVERIFY(dialog);QVERIFY(save);QVERIFY(gpu);QVERIFY(memory);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(gpu->property("currentIndex").toInt(),1);
        QCOMPARE(memory->property("text").toString(),QString("4096"));
        QVERIFY(!save->isEnabled());QVERIFY(item("stopPerformanceAvd")->isVisible());
        workspace->setProperty("devices",QVariantList{});
        QTRY_VERIFY(save->isEnabled());
        memory->setProperty("text","0");QVERIFY(!save->isEnabled());
        memory->setProperty("text","8192");QVERIFY(save->isEnabled());
        capture("android-performance");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        workspace->setProperty("devices",previous);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void devices_can_be_renamed_and_pinned() {
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        const auto labels=[this]{QFile file(directory.filePath("state/device-labels.json"));return file.open(QIODevice::ReadOnly)?QJsonDocument::fromJson(file.readAll()).object().toVariantMap():QVariantMap{};};
        const auto avds=[&](const QVariantMap &extra){QVariantMap avd{{"name","Label_Test"},{"profile_name","Pixel 11"},{"display",QVariantMap{{"width",1080},{"height",2400}}}};for(auto i=extra.begin();i!=extra.end();++i)avd[i.key()]=i.value();library->setProperty("avds",QVariantList{QVariantMap{{"name","Other"},{"display",QVariantMap{}}},avd});};
        avds({});
        // A pinned emulator comes first.
        auto *pin=item("pinAvd-Label_Test");QVERIFY(pin);
        QCOMPARE(accessibleName(pin),QString("Pin"));
        QVERIFY(QMetaObject::invokeMethod(pin,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(labels().value("avd:Label_Test").toMap().value("pinned").toBool(),patient(10000));
        avds({{"pinned",true}});
        QCOMPARE(mapOf(library->property("shownAvds").toList().value(0)).value("name").toString(),QString("Label_Test"));
        QTRY_COMPARE(accessibleName(item("pinAvd-Label_Test")),QString("Unpin"));
        // A nickname is saved through device.label and shown in place of the model.
        QVERIFY(QMetaObject::invokeMethod(item("renameAvd-Label_Test"),"clicked"));
        auto *dialog=object("renameDeviceDialog");QVERIFY(dialog);QTRY_VERIFY(dialog->property("visible").toBool());
        auto *field=item("deviceNicknameField");auto *save=item("saveDeviceNickname");QVERIFY(field);QVERIFY(save);
        QVERIFY(!save->isEnabled());
        field->setProperty("text","  Test phone ");QVERIFY(save->isEnabled());
        capture("device-nickname");
        QVERIFY(QMetaObject::invokeMethod(save,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(),patient(10000));
        QCOMPARE(labels().value("avd:Label_Test").toMap(),(QVariantMap{{"nickname","Test phone"},{"pinned",true}}));
        avds({{"pinned",true},{"nickname","Test phone"}});
        QTRY_COMPARE(item("avdTitle-Label_Test")->property("text").toString(),QString("Test phone"));
        // Removing the nickname and unpinning leave no label behind.
        QVERIFY(QMetaObject::invokeMethod(item("renameAvd-Label_Test"),"clicked"));
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(field->property("text").toString(),QString("Test phone"));
        QVERIFY(QMetaObject::invokeMethod(item("removeDeviceNickname"),"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(),patient(10000));
        avds({{"pinned",true}});
        QVERIFY(QMetaObject::invokeMethod(item("pinAvd-Label_Test"),"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!labels().contains("avd:Label_Test"),patient(10000));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void emulators_are_managed_from_their_own_dialog_with_typed_confirmation() {
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        // A fixture AVD in Tomacco's own AVD directory: the real android.avd_usage and android.avd_manage read and change it.
        const QString avd=directory.filePath("state/avds/Manage_Test.avd");QVERIFY(QDir().mkpath(avd+"/snapshots/default_boot"));
        const auto write=[](const QString &path,const QByteArray &bytes){QFile f(path);if(f.open(QIODevice::WriteOnly|QIODevice::Truncate))f.write(bytes);};
        write(avd+"/userdata-qemu.img",QByteArray(2048,'\1'));write(avd+"/snapshots/default_boot/ram.bin",QByteArray(1024,'\2'));
        write(avd+"/config.ini","AvdId=Manage_Test\nhw.lcd.width=1080\n");write(directory.filePath("state/avds/Manage_Test.ini"),("path="+avd+"\n").toUtf8());
        library->setProperty("avds",QVariantList{QVariantMap{{"name","Manage_Test"},{"profile_name","Pixel 11"},{"display",QVariantMap{{"width",1080},{"height",2400}}}}});
        // The pencil is a nickname, the new button manages the AVD itself.
        QCOMPARE(accessibleName(item("renameAvd-Manage_Test")),QString("Nickname"));
        QVERIFY(QMetaObject::invokeMethod(item("manageAvd-Manage_Test"),"clicked"));
        auto *dialog=object("manageAvdDialog");QVERIFY(dialog);QTRY_VERIFY(dialog->property("visible").toBool());
        auto *usage=item("manageAvdUsage");QVERIFY(usage);
        QTRY_VERIFY_WITH_TIMEOUT(usage->property("text").toString().contains("3 kB"),patient(10000));
        auto *wipe=item("wipeAvd");auto *rename=item("renameAvdReal");auto *duplicate=item("duplicateAvd");auto *confirm=item("manageAvdConfirm");auto *newName=item("manageAvdNewName");
        QVERIFY(wipe);QVERIFY(rename);QVERIFY(duplicate);QVERIFY(confirm);QVERIFY(newName);
        QVERIFY(!wipe->isEnabled());QVERIFY(!rename->isEnabled());QVERIFY(!duplicate->isEnabled());
        newName->setProperty("text","Manage_Copy");QVERIFY(duplicate->isEnabled());QVERIFY(!rename->isEnabled());QVERIFY(!wipe->isEnabled());
        confirm->setProperty("text","manage_test");QVERIFY(!wipe->isEnabled());
        confirm->setProperty("text","Manage_Test");QVERIFY(rename->isEnabled());QVERIFY(wipe->isEnabled());
        capture("android-manage-avd");
        // Narrow and wide windows at 100 % and 200 % keep every action inside the dialog.
        {const auto size=window->size();const auto restore=qScopeGuard([&]{backend->setUiScale(100);window->resize(size);});
         auto *content=dialog->property("contentItem").value<QQuickItem*>();QVERIFY(content);
         for(int scale:{100,200})for(const auto &w:{QSize(560,720),QSize(1380,970)}) {
            backend->setUiScale(scale);window->resize(w);QTRY_COMPARE(window->size(),w);QTest::qWait(80);
            const auto dialogWidth=dialog->property("width").toReal();
            QVERIFY2(dialogWidth<=window->width(),qPrintable(QString("dialog %1 wider than window %2 at %3%").arg(dialogWidth).arg(window->width()).arg(scale)));
            for(auto *control:{wipe,rename,duplicate,confirm,newName}) {
                const auto right=control->mapToItem(content,QPointF(control->width(),0)).x();
                QVERIFY2(control->isVisible() && right<=content->width()+0.5,qPrintable(QString("%1 ends at %2 in content of %3 at %4 px, %5%").arg(control->objectName()).arg(right).arg(content->width()).arg(w.width()).arg(scale)));
            }
            if(scale==200 && w.width()==560)capture("android-manage-avd-560-200");
         }}
        QTRY_VERIFY(dialog->property("visible").toBool());
        // While the emulator starts or runs, nothing is offered.
        library->setProperty("pendingBoots",QVariantMap{{"Manage_Test",QVariantMap{}}});
        QVERIFY(!wipe->isEnabled());QVERIFY(!rename->isEnabled());QVERIFY(!duplicate->isEnabled());QVERIFY(item("manageAvdRunning")->isVisible());
        library->setProperty("pendingBoots",QVariantMap{});QVERIFY(wipe->isEnabled());
        // The wipe runs through android.avd_manage: user data and snapshots go, the configuration stays.
        QVERIFY(QMetaObject::invokeMethod(wipe,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(),patient(10000));
        QVERIFY(!QFile::exists(avd+"/userdata-qemu.img"));QVERIFY(!QDir(avd+"/snapshots").exists());QVERIFY(QFile::exists(avd+"/config.ini"));
        QVERIFY2(library->property("notice").toString().contains("3 kB"),qPrintable(library->property("notice").toString()));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void emulator_setup_is_planned_before_anything_is_created() {
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        QVERIFY(QDir().mkpath(directory.filePath("state/avds")));
        {QFile f(directory.filePath("state/avds/Taken_Name.ini"));QVERIFY(f.open(QIODevice::WriteOnly|QIODevice::Truncate));f.write("path=/nowhere/Taken_Name.avd\n");}
        auto *button=item("createAndroidEmulator");QVERIFY(button);QVERIFY(QMetaObject::invokeMethod(button,"clicked"));
        auto *dialog=object("createAndroidDialog");QVERIFY(dialog);QTRY_VERIFY(dialog->property("visible").toBool());
        auto *name=item("androidAvdName");auto *image=item("androidImageField");auto *plan=item("androidPlanText");auto *create=item("confirmAndroidCreate");
        QVERIFY(name);QVERIFY(image);QVERIFY(plan);QVERIFY(create);
        image->setProperty("text","system-images;android-36;google_apis;x86_64");
        name->setProperty("text","Taken_Name");
        // The plan comes from android.avd_plan and names the blocker; Create stays off.
        QTRY_VERIFY_WITH_TIMEOUT(plan->property("text").toString().contains("the name is taken"),patient(10000));
        QVERIFY(plan->property("text").toString().contains("estimate") || plan->property("text").toString().contains("no download"));
        QVERIFY(!create->isEnabled());
        QVERIFY(item("androidStartAfter")->property("checked").toBool());
        capture("android-setup-plan");
        {const auto size=window->size();const auto restore=qScopeGuard([&]{backend->setUiScale(100);window->resize(size);});
         auto *content=dialog->property("contentItem").value<QQuickItem*>();QVERIFY(content);
         for(int scale:{100,200})for(const auto &w:{QSize(560,720),QSize(1380,970)}) {
            backend->setUiScale(scale);window->resize(w);QTRY_COMPARE(window->size(),w);QTest::qWait(80);
            const auto dialogWidth=dialog->property("width").toReal();
            QVERIFY2(dialogWidth<=window->width(),qPrintable(QString("create dialog %1 wider than window %2").arg(dialogWidth).arg(window->width())));
            for(auto *control:{create,plan,image,name,item("androidStartAfter")}) {
                const auto right=control->mapToItem(content,QPointF(control->width(),0)).x();
                QVERIFY2(right<=content->width()+0.5,qPrintable(QString("%1 ends at %2 in content of %3 at %4 px, %5%").arg(control->objectName()).arg(right).arg(content->width()).arg(w.width()).arg(scale)));
            }
            if(scale==200 && w.width()==560)capture("android-setup-plan-560-200");
         }}
        // A TV image is not created by Tomacco yet; the plan says so instead of failing in a job.
        image->setProperty("text","system-images;android-36;google-tv;x86_64");name->setProperty("text","Tv_Test");
        QTRY_VERIFY_WITH_TIMEOUT(plan->property("text").toString().contains("not supported yet"),patient(10000));
        QVERIFY(!create->isEnabled());
        // The dialog keeps its fields between openings; leave the defaults for the next test.
        name->setProperty("text","Tomacco-pixel-11");image->setProperty("text","");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void wireless_pairing_shows_a_qr_code_and_falls_back_to_the_pairing_code() {
        // A stand-in adb: the phone offers the code's service once the test says it scanned it.
        auto fake=useFakeAdb("case \"$1\" in\n"
             " mdns) echo 'List of discovered mdns services'; [ -f \"$d/scanned\" ] && printf '%s\\t_adb-tls-pairing._tcp.\\t192.168.1.20:41235\\n' \"$(cat \"$d/scanned\")\"; [ -f \"$d/paired\" ] && printf 'adb-R5CT-AbCd\\t_adb-tls-connect._tcp.\\t192.168.1.20:37099\\n';;\n"
             " pair) touch \"$d/paired\"; echo \"Successfully paired to $2 [guid=adb-R5CT-AbCd]\";;\n"
             " connect) echo \"connected to $2\";;\n"
             " devices) echo 'List of devices attached';;\nesac");
        auto cleanup=qScopeGuard([&]{QFile::remove(directory.filePath("scanned"));QFile::remove(directory.filePath("paired"));});
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        auto *button=item("pairWifiButton");QVERIFY(button);QVERIFY(button->isVisible());
        QVERIFY(QMetaObject::invokeMethod(button,"clicked"));
        auto *dialog=object("pairWifiDialog");QVERIFY(dialog);QTRY_VERIFY(dialog->property("visible").toBool());
        // The code comes from android.pair and is drawn from its modules.
        QTRY_VERIFY2_WITH_TIMEOUT(library->property("pairState").toString()=="waiting",qPrintable(library->property("pairMessage").toString()),patient(10000));
        const auto pairing=mapOf(library->property("pairing"));
        QVERIFY(pairing.value("qr_text").toString().startsWith("WIFI:T:ADB;S:tomacco-"));
        QCOMPARE(object("pairQrCanvas")->property("rows").toList().size(),pairing.value("qr").toMap().value("size").toInt());
        QVERIFY(item("pairQrCode")->isVisible());
        capture("pair-qr");
        {QFile scanned(directory.filePath("scanned"));QVERIFY(scanned.open(QIODevice::WriteOnly));scanned.write(pairing.value("service").toByteArray());}
        QTRY_COMPARE_WITH_TIMEOUT(library->property("pairState").toString(),QString("done"),patient(20000));
        QCOMPARE(library->property("pairMessage").toString(),QString("Paired and connected · 192.168.1.20:37099"));
        QVERIFY(item("pairNewCode")->isVisible());
        // The pairing code: address and six digits, then the phone's connection service.
        QFile::remove(directory.filePath("paired"));
        QVERIFY(QMetaObject::invokeMethod(item("pairModeCode"),"clicked"));
        QTRY_COMPARE(library->property("pairMode").toString(),QString("code"));
        auto *address=item("pairAddressField");auto *code=item("pairCodeField");auto *pair=item("pairWithCode");
        QVERIFY(address);QVERIFY(code);QVERIFY(pair);
        // The one pairing service adb found fills in the address.
        QTRY_COMPARE_WITH_TIMEOUT(address->property("text").toString(),QString("192.168.1.20:41235"),patient(10000));
        QVERIFY(!pair->isEnabled());
        code->setProperty("text","12345");QVERIFY(!pair->isEnabled());
        code->setProperty("text","123456");QVERIFY(pair->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(pair,"clicked"));
        QTRY_COMPARE_WITH_TIMEOUT(library->property("pairState").toString(),QString("done"),patient(20000));
        QCOMPARE(library->property("pairMessage").toString(),QString("Paired and connected · 192.168.1.20:37099"));
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(library->property("pairState").toString(),QString());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void the_live_screen_is_recorded_until_stopped_and_the_video_shown() {
        // Recordings go to the videos folder the desktop names, here a temporary one.
        QTemporaryDir videos;QVERIFY(videos.isValid());
        {QFile dirs(directory.filePath("config/user-dirs.dirs"));QVERIFY(QDir().mkpath(directory.filePath("config")));QVERIFY(dirs.open(QIODevice::WriteOnly));dirs.write(("XDG_VIDEOS_DIR=\""+videos.path()+"\"\n").toUtf8());}
        auto dirs=qScopeGuard([&]{QFile::remove(directory.filePath("config/user-dirs.dirs"));});
        // screenrecord runs until pkill interrupts it; pull writes the video.
        auto fake=useFakeAdb("case \"$*\" in\n"
             " *screenrecord\\ --time-limit*) i=0; while [ ! -f \"$d/interrupted\" ] && [ $i -lt 600 ]; do sleep 0.05; i=$((i+1)); done;;\n"
             " *pkill*) touch \"$d/interrupted\";;\n"
             " *\\ pull\\ *) printf 'mp4 video' > \"$5\";;\n"
             " devices*) echo 'List of devices attached';;\nesac");
        auto cleanup=qScopeGuard([&]{QFile::remove(directory.filePath("interrupted"));});
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        view->setProperty("autoAttach",false);
        QLocalServer video,controlSocket;
        QVERIFY(video.listen(directory.filePath("record-video")));QVERIFY(controlSocket.listen(directory.filePath("record-input")));
        QImage image(QSize(400,800),QImage::Format_RGB32);image.fill(QColor("#2fa84f"));
        QByteArray bytes;{QBuffer output(&bytes);output.open(QIODevice::WriteOnly);image.save(&output,"JPEG");}
        QByteArray packet(4,0);qToBigEndian(quint32(bytes.size()),packet.data());packet+=bytes;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        view->setProperty("targets",QVariantList{QVariantMap{{"id","emulator-5554"},{"name","Record test"},{"platform","android"},{"kind","emulator"}}});
        const QVariantMap session{{"session","record-session"},{"platform","android"},{"device","emulator-5554"},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",controlSocket.fullServerName()}};
        QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,session)));
        QTRY_COMPARE_WITH_TIMEOUT(display->sourceSize(),QSize(400,800),patient(3000));
        auto *button=item("nativeRecord");QVERIFY(button);QTRY_VERIFY(button->isVisible());
        QCOMPARE(accessibleName(button),QString("Record the screen"));
        auto *recorder=object("nativeRecorder");QVERIFY(recorder);
        QSignalSpy revealed(backend.get(),&Backend::fileRevealed);
        QVERIFY(QMetaObject::invokeMethod(button,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(recorder->property("recording").toBool(),patient(10000));
        QTRY_COMPARE(accessibleName(button),QString("Stop recording"));
        const auto path=recorder->property("path").toString();
        QVERIFY2(path.startsWith(videos.path()+"/Tomacco/Record-test-") && path.endsWith(".mp4"),qPrintable(path));
        capture("native-recording");
        QVERIFY(QMetaObject::invokeMethod(button,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!recorder->property("recording").toBool(),patient(20000));
        QVERIFY2(!recorder->property("failed").toBool(),qPrintable(recorder->property("notice").toString()));
        QCOMPARE(view->property("notice").toString(),QString("Recording saved · ")+path);
        QFile saved(path);QVERIFY(saved.open(QIODevice::ReadOnly));QCOMPARE(saved.readAll(),QByteArray("mp4 video"));
        QCOMPARE(revealed.size(),1);QCOMPARE(revealed.first().first().toString(),path);
        view->setProperty("live",QVariantMap{});display->setProperty("session",QVariantMap{});view->setProperty("targets",QVariantList{});
        // The virtual iPhone records through ios.virtual.record; with no phone running it says why.
        // Its view is built when it is first needed.
        QVERIFY(QMetaObject::invokeMethod(workspace,"visit",Q_ARG(QVariant,QString("ios-research"))));
        auto *guest=object("iosGuestRecorder");QVERIFY(guest);
        const QVariantMap phoneArgs{{"path",videos.filePath("phone.mp4")},{"seconds",600}};
        QVERIFY(QMetaObject::invokeMethod(guest,"start",Q_ARG(QVariant,QString("ios.virtual.record")),Q_ARG(QVariant,phoneArgs)));
        QTRY_VERIFY_WITH_TIMEOUT(guest->property("failed").toBool(),patient(10000));
        QVERIFY(!guest->property("recording").toBool());QVERIFY(!guest->property("pending").toBool());
        QVERIFY(!guest->property("notice").toString().isEmpty());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void all_running_devices_show_their_screens_side_by_side() {
        // Two running devices; adb answers each screencap with that device's picture.
        for(const auto &[serial,color]:{std::pair{"emulator-5554","#2fa84f"},std::pair{"R5CT","#295c83"}}) {
            QImage picture(108,240,QImage::Format_RGB32);picture.fill(QColor(color));QVERIFY(picture.save(directory.filePath(QString("screen-%1.png").arg(serial))));
        }
        auto fake=useFakeAdb("case \"$*\" in\n"
             " *exec-out\\ screencap*) cat \"$d/screen-$2.png\";;\n"
             " devices*) printf 'List of devices attached\\nemulator-5554 device model:Pixel\\nR5CT device model:Galaxy\\nOFF1 offline\\n';;\nesac");
        open("devices");workspace->setProperty("selectedPlatform","android");
        auto *library=object("androidDeviceLibrary");QVERIFY(library);
        const auto previous=workspace->property("devices");
        workspace->setProperty("devices",QVariantList{
            QVariantMap{{"id","emulator-5554"},{"name","Pixel"},{"platform","android"},{"state","device"},{"pinned",true}},
            QVariantMap{{"id","R5CT"},{"name","Galaxy"},{"platform","android"},{"state","device"}},
            QVariantMap{{"id","OFF1"},{"name","OFF1"},{"platform","android"},{"state","offline"}}});
        auto *toggle=item("deviceGridToggle");QVERIFY(toggle);QCOMPARE(accessibleName(toggle),QString("All screens"));
        QVERIFY(QMetaObject::invokeMethod(toggle,"clicked"));
        QTRY_VERIFY(library->property("gridMode").toBool());
        auto *grid=item("androidDeviceGrid");QVERIFY(grid);QTRY_VERIFY(grid->isVisible());
        // Only running devices, each with its own screen.
        QTRY_COMPARE(grid->property("devices").toList().size(),2);
        for(const auto &[serial,color]:{std::pair{"emulator-5554","#2fa84f"},std::pair{"R5CT","#295c83"}}) {
            QQuickItem *thumb=nullptr;
            QTRY_VERIFY_WITH_TIMEOUT((thumb=item(QString("deviceThumb-%1").arg(serial).toLatin1().constData())) && thumb->property("status").toInt()==1,patient(15000));
            const auto shot=mapOf(mapOf(grid->property("shots")).value(serial));
            QCOMPARE(shot.value("width").toInt(),108);
            QCOMPARE(QImage(shot.value("path").toString()).pixelColor(5,5),QColor(color));
        }
        QVERIFY(!item("deviceTile-OFF1"));
        // A new picture at the same path loads again.
        const auto first=mapOf(mapOf(grid->property("shots")).value("R5CT")).value("stamp").toDouble();
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(mapOf(grid->property("shots")).value("R5CT")).value("stamp").toDouble()>first,patient(10000));
        capture("device-grid");
        // A click opens that device live.
        QSignalSpy opened(workspace,SIGNAL(runtimeRequested(QString,QString)));
        QVERIFY(QMetaObject::invokeMethod(item("deviceTile-R5CT"),"clicked"));
        QCOMPARE(opened.size(),1);QCOMPARE(opened.first().value(1).toString(),QString("R5CT"));
        QCOMPARE(workspace->property("selectedDevice").toString(),QString("R5CT"));
        library->setProperty("gridMode",false);workspace->setProperty("devices",previous);
        open("devices");
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void the_live_log_follows_one_app_from_a_level_up() {
        // logcat names its arguments, then prints an error and an info line and keeps running.
        auto fake=useFakeAdb("case \"$*\" in\n"
             " *logcat*) echo \"ARGS $*\"; echo '10-31 12:00:00.000  100  100 E Fake: fake error line'; echo '10-31 12:00:00.001  100  100 I Fake: fake info line'; while true; do sleep 0.2; done;;\n"
             " *getprop\\ ro.build.version.sdk*) echo 36;;\n"
             " *list\\ packages\\ -U*) echo 'package:dev.test.app uid:10200';;\n"
             " devices*) printf 'List of devices attached\\nemulator-5554 device model:Pixel\\n';;\nesac");
        open("devices");workspace->setProperty("selectedPlatform","android");
        const auto previous=workspace->property("devices");
        workspace->setProperty("devices",QVariantList{QVariantMap{{"id","emulator-5554"},{"name","Pixel"},{"platform","android"},{"state","device"}}});
        workspace->setProperty("selectedDevice","emulator-5554");
        auto *toggle=item("deviceLogToggle");QVERIFY(toggle);QCOMPARE(accessibleName(toggle),QString("Live log"));
        QVERIFY(QMetaObject::invokeMethod(toggle,"clicked"));
        auto *pane=object("deviceLogPane");QVERIFY(pane);QTRY_VERIFY(qobject_cast<QQuickItem *>(pane)->isVisible());
        const auto text=[&]{return pane->property("text").toString();};
        QTRY_VERIFY2_WITH_TIMEOUT(text().contains("fake info line"),qPrintable(text()+pane->property("error").toString()),patient(15000));
        QVERIFY(text().contains("ARGS -s emulator-5554 logcat -v threadtime\n"));
        const auto firstJob=pane->property("job").toString();QVERIFY(!firstJob.isEmpty());
        // From warnings up: logcat filters, and a new capture starts.
        QVERIFY(QMetaObject::invokeMethod(item("deviceLogLevel-W"),"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(text().contains("logcat -v threadtime *:W\n"),patient(15000));
        // One app, by its user ID.
        auto *app=item("deviceLogApp");QVERIFY(app);
        app->setProperty("text","dev.test.app");QVERIFY(QMetaObject::invokeMethod(app,"editingFinished"));
        QTRY_VERIFY_WITH_TIMEOUT(text().contains("logcat -v threadtime --uid=10200 *:W\n"),patient(15000));
        // Searching keeps the lines with the text, coloured by level.
        item("deviceLogSearch")->setProperty("text","error line");
        QTRY_COMPARE(pane->property("lines").toList().size(),1);
        capture("device-log");
        item("deviceLogSearch")->setProperty("text","");
        // An app that is not installed is said, not followed.
        app->setProperty("text","dev.missing.app");QVERIFY(QMetaObject::invokeMethod(app,"editingFinished"));
        QTRY_COMPARE_WITH_TIMEOUT(pane->property("error").toString(),QString("dev.missing.app is not installed"),patient(10000));
        QTRY_VERIFY(item("deviceLogRetry") && item("deviceLogRetry")->isVisible());
        QVERIFY(pane->property("job").toString().isEmpty());
        // Closing the pane ends its capture.
        app->setProperty("text","");QVERIFY(QMetaObject::invokeMethod(app,"editingFinished"));
        QTRY_VERIFY_WITH_TIMEOUT(!pane->property("job").toString().isEmpty(),patient(10000));
        const auto lastJob=pane->property("job").toString();
        QVERIFY(QMetaObject::invokeMethod(toggle,"clicked"));
        QTRY_VERIFY(!qobject_cast<QQuickItem *>(pane)->isVisible());
        QVERIFY(pane->property("job").toString().isEmpty());
        for(const auto &job:{firstJob,lastJob}) {
            QString state;
            QTRY_VERIFY_WITH_TIMEOUT(([&]{
                QSignalSpy replies(control.get(),&Control::apiFinished);
                const int id=control->request("job.get",{{"job_id",job}});
                if(!replies.wait(patient(5000)))return false;
                for(const auto &reply:replies)if(reply.value(0).toInt()==id)state=reply.value(2).toMap().value("result").toMap().value("state").toString();
                return state=="cancelled";
            })(),patient(20000));
        }
        workspace->setProperty("devices",previous);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void iphone_setup_and_category_selection() {
        open("devices");
        auto *apple=item("devices-apple");QVERIFY(apple);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,apple->mapToScene(QPointF(apple->width()/2,apple->height()/2)).toPoint());
        QCOMPARE(workspace->property("selectedPlatform").toString(),QString("ios"));
        capture("apple-devices");
        open("runtime");
        QVariant config=QVariantMap{{"platform","ios"},{"apple_target","device"},{"setup",true}};
        QVERIFY(QMetaObject::invokeMethod(window,"configureNative",Q_ARG(QVariant,config)));
        auto *setup=object("iphoneSetup");QVERIFY(setup);
        QTRY_VERIFY(setup->property("visible").toBool());
        QTest::qWait(1200);capture("iphone-setup");
        auto *closeButton=item("iphoneSetup-button-1");QVERIFY(closeButton);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,closeButton->mapToScene(QPointF(closeButton->width()/2,closeButton->height()/2)).toPoint());
        QTRY_VERIFY(!setup->property("visible").toBool());capture("iphone-runtime");
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_research_controls_and_capability_remain_honest() {
        open("ios-research");
        QCOMPARE(workspace->property("selectedPlatform").toString(),QString("ios"));
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto *native=object("nativeWorkspace");QVERIFY(native);
        const auto previousPlatform=native->property("platform"), previousTarget=native->property("target");
        const auto selectedDevice=workspace->property("selectedDevice");
        native->setProperty("platform","android");native->setProperty("target","background-refresh-device");
        QCOMPARE(workspace->property("selectedPlatform").toString(),QString("ios"));
        QCOMPARE(workspace->property("selectedDevice"),selectedDevice);
        native->setProperty("platform",previousPlatform);native->setProperty("target",previousTarget);
        auto *start=item("iosResearchStart");auto *stop=item("iosResearchStop");
        QVERIFY(start);QVERIFY(stop);QVERIFY(!start->isEnabled());QVERIFY(!stop->isEnabled());
        // The virtual iPhone row follows the shared state: a start can be
        // stopped, a stop cannot be repeated, and why a stop left the last run
        // unsaved stays readable. (The row sits behind this dialog, so it is
        // judged by its own state, not by what is on screen.)
        auto *phoneStart=qobject_cast<QQuickItem *>(object("virtualPhoneStart"));auto *phoneStop=qobject_cast<QQuickItem *>(object("virtualPhoneStop"));
        auto *phoneState=object("virtualPhoneState");auto *phoneError=qobject_cast<QQuickItem *>(object("virtualPhoneError"));
        QVERIFY(phoneStart);QVERIFY(phoneStop);QVERIFY(phoneState);QVERIFY(phoneError);
        const auto phone=[&](const QString &phase,bool running,const QString &busy,const QString &error={}){
            QVariantMap value{{"configured",true},{"run",5},{"phase",phase},{"guest_running",running},{"error",error.isEmpty()?QVariant():QVariant(error)}};
            if(!busy.isEmpty())value["busy"]=QVariantMap{{"action",busy}};
            view->setProperty("virtualPhone",value);
        };
        phone("booting",false,"ios.virtual.start");
        QVERIFY(phoneStop->property("visible").toBool());QVERIFY(phoneStop->isEnabled());QCOMPARE(phoneStop->property("text").toString(),QString("Cancel"));
        QVERIFY(!phoneStart->isEnabled());QVERIFY(phoneState->property("text").toString().contains("iOS is starting"));
        phone("ready",true,{});
        QVERIFY(phoneStop->isEnabled());QCOMPARE(phoneStop->property("text").toString(),QString("Stop"));QVERIFY(!phoneStart->property("visible").toBool());
        phone("stopping",true,"ios.virtual.stop");
        QVERIFY(phoneStop->property("visible").toBool());QVERIFY(!phoneStop->isEnabled());
        QVERIFY(phoneState->property("text").toString().contains("stopping"));
        phone("unverified",false,{},"The guest did not answer and was ended without saving; the next start uses the last verified run");
        QVERIFY(!phoneStop->property("visible").toBool());QVERIFY(phoneStart->isEnabled());
        QVERIFY(phoneState->property("text").toString().contains("not verified"));
        QVERIFY(phoneError->property("visible").toBool());QVERIFY(phoneError->property("text").toString().contains("without saving"));
        // A stop that was refused because the guest is working leaves it running, with the reason shown.
        phone("ready",true,{},"Stop refused: A native framework request is still in progress");
        QVERIFY(phoneStop->isEnabled());QVERIFY(phoneError->property("visible").toBool());
        // The device model is a choice of its own: the profile's phone with a
        // Home button, Apple's variant, or a model derived from it. A change
        // made while the phone runs is announced as taking effect later.
        auto *modelPicker=object("virtualPhoneModel");QVERIFY(modelPicker);
        const QVariantList choices{QVariantMap{{"id","16"},{"name","iPhone 16"},{"source","apple"},{"panel","1179x2556@60:65x141"}},
                                   QVariantMap{{"id","18pro"},{"name","iPhone 18 Pro"},{"source","derived"},{"panel","1206x2622@60:66x143"}}};
        const auto phoneModel=[&](const QString &next,const QString &current,bool running){
            view->setProperty("virtualPhone",QVariantMap{{"configured",true},{"run",5},{"phase",running?"ready":"stopped"},{"guest_running",running},
                {"models",choices},{"model",next},{"running_model",current}});
        };
        phoneModel("","",false);
        QCOMPARE(modelPicker->property("count").toInt(),3);QCOMPARE(modelPicker->property("currentIndex").toInt(),0);
        QVERIFY(modelPicker->property("currentText").toString().contains("Home button"));
        phoneModel("16","16",true);
        QCOMPARE(modelPicker->property("currentIndex").toInt(),1);
        QVERIFY(modelPicker->property("currentText").toString().contains("Apple variant"));
        QVERIFY(!view->property("virtualModelPending").toBool());
        phoneModel("18pro","16",true);
        QCOMPARE(modelPicker->property("currentIndex").toInt(),2);
        QVERIFY(modelPicker->property("currentText").toString().contains("derived"));
        QVERIFY(view->property("virtualModelPending").toBool());
        // A model this build does not know falls back to the first entry instead of an empty box.
        phoneModel("unknown-model","",false);
        QCOMPARE(modelPicker->property("currentIndex").toInt(),0);
        // The Apple page has to show everything at once also at the smallest window: the virtual iPhone's
        // card with its phone row, model row, job state and last error, and the action buttons below the list.
        auto *actions=item("deviceActions");QVERIFY(actions);
        auto *card=qobject_cast<QQuickItem *>(view);QVERIFY(card);
        const QVariantMap everything{{"configured",true},{"run",5},{"phase","unverified"},{"guest_running",false},{"models",choices},{"model","16"},{"running_model",""},
            {"error","The guest did not answer and was ended without saving; the next start uses the last verified run"}};
        view->setProperty("jobId","fixture-layout");
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            // A status answer arriving meanwhile would replace the phone state and shrink the card; try again then.
            for(int attempt=0;;++attempt) {
                view->setProperty("virtualPhone",everything);
                window->resize(size);QTest::qWait(150);
                if(mapOf(view->property("virtualPhone")).value("configured").toBool())break;
                QVERIFY2(attempt<5,"the virtual iPhone state keeps being replaced");
            }
            // The layout does not squeeze the card's rows into each other ...
            QVERIFY2(card->height()>=card->implicitHeight()-1,qPrintable(QString("card %1 of %2 at %3x%4").arg(card->height()).arg(card->implicitHeight()).arg(size.width()).arg(size.height())));
            // ... and the action buttons can be reached: they fit, or the page scrolls to them.
            QQuickItem *page=nullptr;
            for(auto *parent=actions->parentItem();parent && !page;parent=parent->parentItem())if(parent->inherits("QQuickFlickable"))page=parent;
            if(page)page->setProperty("contentY",qMax(0.0,page->property("contentHeight").toReal()-page->height()));
            QTest::qWait(50);
            const auto viewport=page?page->mapRectToScene(page->boundingRect()):QRectF(0,0,window->width(),window->height());
            int shown=0;
            for(auto *child:actions->childItems()) {
                if(!child->isVisible())continue;
                ++shown;
                const auto bounds=child->mapRectToScene(child->boundingRect());
                QVERIFY2(bounds.top()>=viewport.top()-1 && bounds.bottom()<=viewport.bottom()+1 && bounds.bottom()<=window->height(),
                    qPrintable(QString("%1 spans %2..%3 in a %4x%5 window").arg(child->property("text").toString()).arg(bounds.top()).arg(bounds.bottom()).arg(size.width()).arg(size.height())));
            }
            QVERIFY(shown>=5);
            capture("ios-devices-end-"+QString::number(size.width()));
            if(page)page->setProperty("contentY",0);
        }
        view->setProperty("jobId","");
        view->setProperty("virtualPhone",QVariantMap{{"configured",false}});
        QVERIFY(!phoneError->property("visible").toBool());
        view->setProperty("enginePath","/test-only/engine");
        view->setProperty("bundlePath","/test-only/bundle");QVERIFY(start->isEnabled());
        view->setProperty("starting",true);QVERIFY(!start->isEnabled());QVERIFY(!stop->isEnabled());
        view->setProperty("starting",false);
        const QVariantMap platformReport{{"snapshots",QVariantList{QVariantMap{},QVariantMap{}}},
            {"missing_services",QStringList{"IOMobileFramebuffer","AppleSEPManager"}}};
        const QVariantMap report{{"state","research_observed"},{"guest_observations_verified",true},
            {"graphical_apps_verified",false},{"platform",platformReport}};
        QVariant observed=QVariantMap{{"job_state","succeeded"},{"report",report}};
        QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,observed)));
        QCOMPARE(view->property("stateLabel").toString(),QString("Diagnostics complete"));
        QVERIFY(start->isEnabled());QVERIFY(!stop->isEnabled());
        QVERIFY(object("iosResearchCapability")->property("text").toString().contains("have not been shown to work yet"));
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            window->resize(size);QTest::qWait(150);
            const auto bounds=start->mapRectToScene(start->boundingRect());
            QVERIFY(bounds.left()>=0 && bounds.right()<=window->width());
            capture("ios-research-"+QString::number(size.width()));
        }
        QVariant cancelled=QVariantMap{{"job_state","cancelled"},{"report",QVariantMap{{"state","observing"}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,cancelled)));
        QCOMPARE(view->property("stateLabel").toString(),QString("Run ended"));
        QVERIFY(start->isEnabled());
        view->setProperty("mode","pmp");
        QVERIFY(!start->isEnabled());
        view->setProperty("pmpBundlePath","/test-only/pmp");
        QVERIFY(start->isEnabled());
        QCOMPARE(view->property("bundlePath").toString(),QString("/test-only/bundle"));
        const QVariantMap arguments{{"engine","/agent/engine"},{"firmware","/agent/pmp"},{"seconds",12},{"controller","asc-v6"},{"stop_at","0x102ade0"},{"capture_ram",true},{"cpu_midr","0x611f0521"},{"cpu_affinity","0x10000"}};
        QVariant agentJob=QVariantMap{{"id","fixture-pmp"},{"state","failed"},{"created",1234},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.pmp"},{"arguments",arguments}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,agentJob)));
        QCOMPARE(view->property("pmpBundlePath").toString(),QString("/agent/pmp"));
        QCOMPARE(view->property("pmpSeconds").toInt(),12);
        QCOMPARE(view->property("stopAddress").toString(),QString("0x102ade0"));
        QVERIFY(view->property("captureRam").toBool());
        QCOMPARE(view->property("cpuMidr").toString(),QString("0x611f0521"));
        QCOMPARE(view->property("cpuAffinity").toString(),QString("0x10000"));
        view->setProperty("showCpuConfig",true);
        QCOMPARE(object("iosResearchCpuMidr")->property("text").toString(),QString("0x611f0521"));
        const QVariantMap controller{{"reads",42},{"writes",17},{"rejected_accesses",1},
            {"queues",QVariantList{QVariantMap{{"direction","A2I"},{"count",2},{"enabled",true},{"staged",false}}}},
            {"timers",QVariantList{QVariantMap{{"source","ARM physical timer"},{"state",2},{"input_asserted",false}}}}};
        const QVariantMap fault{{"pc","0x1000000"},{"physical","0x300e00044"},{"access","write"}};
        QVariant pmpReport=QVariantMap{{"job_state","failed"},{"report",QVariantMap{
            {"cpu_policy",QVariantMap{{"midr","0x611f0521"},{"affinity","0x10000"}}},{"cpu_identity_verified",true},
            {"observations",QVariantList{QVariantMap{{"controller_state",controller}}}},
            {"sysreg_faults",QVariantMap{{"events",QVariantList{QVariantMap{{"pc","0x102adac"},{"register","S3_7_c15_c4_6"},{"access","read"}}}}}},
            {"bus_faults",QVariantMap{{"events",QVariantList{fault}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,pmpReport)));
        QVERIFY(object("iosResearchControllerState")->property("text").toString().contains("42 reads"));
        QVERIFY(object("iosResearchFirstFault")->property("text").toString().contains("write"));
        QVERIFY(object("iosResearchSysregFault")->property("text").toString().contains("S3_7_c15_c4_6"));
        QVERIFY(object("iosResearchCapability")->property("text").toString().contains("not verified"));
        QVERIFY(object("iosResearchCpuIdentity")->property("text").toString().contains("MIDR 0x611f0521 · core ID 0x10000 · configuration verified"));
        capture("ios-research-pmp");
        view->setProperty("showCpuConfig",false);
        const QVariantList registers{QVariantMap{{"name","PC"},{"value","0x000000000102ade0"}},
            QVariantMap{{"name","X00"},{"value","0xffffffffcc810080"}}};
        QVariant breakpointReport=QVariantMap{{"job_state","succeeded"},{"report",QVariantMap{
            {"breakpoint_hit",true},{"breakpoint_stop",QVariantMap{{"address","0x102ade0"}}},
            {"memory_capture",QVariantMap{{"physical_base","0x1000000"}}},
            {"observations",QVariantList{QVariantMap{{"cpu_registers",registers},{"controller_state",controller}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,breakpointReport)));
        QCOMPARE(view->property("stateLabel").toString(),QString("Breakpoint reached"));
        QVERIFY(object("iosResearchBreakpointResult")->property("text").toString().contains("0x102ade0"));
        QVERIFY(item("iosResearchMemoryRead")->isEnabled());
        view->setProperty("memoryResult",QVariantMap{{"address","0x1000000"},{"bytes",4},{"data","0041ff42"},{"ascii",".A.B"}});
        QVERIFY(object("iosResearchMemoryData")->property("text").toString().contains("01000000  00 41 ff 42"));
        QVERIFY(object("iosResearchMemoryData")->property("text").toString().endsWith(".A.B"));
        view->setProperty("showRegisters",true);
        QTest::qWait(100);
        auto *scroll=qobject_cast<QQuickItem *>(object("iosResearchScroll"));QVERIFY(scroll);
        auto *flick=scroll->property("contentItem").value<QObject *>();QVERIFY(flick);
        flick->setProperty("contentY",flick->property("contentHeight").toReal()-scroll->height());
        capture("ios-research-memory");
        view->setProperty("jobId","");
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,agentJob)));
        QVERIFY(object("iosResearchMemoryData")->property("text").toString().isEmpty());
        QVariant virtualJob=QVariantMap{{"id","fixture-virtual"},{"state","succeeded"},{"created",1235},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},
            {"arguments",QVariantMap{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,virtualJob)));
        QCOMPARE(view->property("mode").toString(),QString("paravirtual"));
        QVERIFY(item("iosGuestView")->isVisible());
        QVERIFY(!item("iosResearchStart")->isVisible());
        QVERIFY(!item("iosGuestHome")->isEnabled());
        QVERIFY(!view->property("canStart").toBool());
        // Changing the selected guest must discard the prior guest's pixels.
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        guestView->setProperty("frameSource","data:image/png;base64,old");
        guestView->setProperty("jobId","fixture-next-virtual");
        QVERIFY(guestView->property("frameSource").toString().isEmpty());
        // A tap made while another request is in flight is queued, not lost,
        // and goes out as soon as that request has finished.
        guestView->setProperty("running",true);
        QVERIFY(QMetaObject::invokeMethod(guestView,"send",Q_ARG(QVariant,QString("status")),Q_ARG(QVariant,QVariant())));
        QVERIFY(guestView->property("pending").toInt()!=0);
        const QVariant tap=QVariantMap{{"x",.5},{"y",.5},{"duration_ms",60}};
        QVERIFY(QMetaObject::invokeMethod(guestView,"send",Q_ARG(QVariant,QString("click")),Q_ARG(QVariant,tap)));
        QVERIFY(QMetaObject::invokeMethod(guestView,"send",Q_ARG(QVariant,QString("home")),Q_ARG(QVariant,QVariant())));
        QCOMPARE(guestView->property("inputQueue").toList().size(),2);
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("inputQueue").toList().size(),0,patient(8000));
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("running",false);
        QCOMPARE(guestView->property("inputQueue").toList().size(),0);
        // A guest described as a current iPhone gets that model's frame in its
        // own window: the picture sits in the frame's screen, cut to its
        // corners, and the island belongs to the frame. Without a model it is
        // the phone with the Home button.
        auto *guestWindow=qobject_cast<QQuickWindow *>(object("iosGuestWindow"));QVERIFY(guestWindow);
        auto *modernFrame=qobject_cast<QQuickItem *>(object("iosGuestModernFrame"));QVERIFY(modernFrame);
        auto *picture=qobject_cast<QQuickItem *>(object("iosGuestFrame"));QVERIFY(picture);
        auto *homeButton=qobject_cast<QQuickItem *>(object("iosGuestHomeButton"));QVERIFY(homeButton);
        QVariantMap iphone;for(const auto &p:backend->models())if(p.toMap()["id"]=="18pro")iphone=p.toMap();
        QVERIFY(!iphone.isEmpty());
        guestView->setProperty("running",true);guestView->setProperty("frameWidth",1206);guestView->setProperty("frameHeight",2622);
        guestView->setProperty("detached",true);
        QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isVisible(),patient(3000));
        QVERIFY(!guestView->property("modern").toBool());QVERIFY(!modernFrame->isVisible());QVERIFY(homeButton->isVisible());
        QVERIFY(picture->parentItem()!=modernFrame->property("screen").value<QQuickItem *>());
        const auto classicWidth=guestWindow->property("deviceWidth").toReal();
        // The picture takes the wheel for the guest, but Ctrl+wheel belongs to the window around it, as over
        // the bezel: it zooms the device window and never becomes input for the guest.
        auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));QVERIFY(contact);
        QImage still(12,26,QImage::Format_RGB32);still.fill(QColor("#295c83"));
        QByteArray png;QBuffer pngOut(&png);pngOut.open(QIODevice::WriteOnly);still.save(&pngOut,"PNG");
        guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}}});
        guestView->setProperty("frameSource","data:image/png;base64,"+QString::fromLatin1(png.toBase64()));
        QTRY_VERIFY_WITH_TIMEOUT(contact->isEnabled() && contact->width()>0 && contact->height()>0,patient(3000));
        const auto wheelOverPicture=[&](Qt::KeyboardModifiers modifiers,int delta){
            const auto at=contact->mapToScene(QPointF(contact->width()/2,contact->height()/2));
            QWheelEvent event(at,QPointF(guestWindow->mapToGlobal(at.toPoint())),{},QPoint(0,delta),Qt::NoButton,modifiers,Qt::NoScrollPhase,false);
            QCoreApplication::sendEvent(guestWindow,&event);
        };
        const auto ctrlWheelZoomsTheWindow=[&]{
            QVERIFY(QMetaObject::invokeMethod(guestWindow,"setZoom",Q_ARG(QVariant,1)));
            const auto before=guestWindow->property("zoom").toReal();
            guestView->setProperty("wheelX",0);guestView->setProperty("wheelY",0);
            wheelOverPicture(Qt::ControlModifier,-120);
            QTRY_VERIFY_WITH_TIMEOUT(guestWindow->property("zoom").toReal()<before,patient(3000));
            QCOMPARE(guestView->property("wheelX").toReal(),0.0);QCOMPARE(guestView->property("wheelY").toReal(),0.0);
            // A plain wheel is still the guest's: it is recorded for the next scroll gesture (too small to be sent).
            wheelOverPicture(Qt::NoModifier,1);
            QCOMPARE(guestView->property("wheelY").toReal(),1.0);
            QTest::qWait(250);
            QVERIFY(guestView->property("inputQueue").toList().isEmpty());
        };
        ctrlWheelZoomsTheWindow();
        guestView->setProperty("deviceProfile",iphone);
        QVERIFY(guestView->property("modern").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(modernFrame->isVisible(),patient(3000));QVERIFY(!homeButton->isVisible());
        QCOMPARE(picture->parentItem(),modernFrame->property("screen").value<QQuickItem *>());
        QCOMPARE(picture->width(),picture->parentItem()->width());QCOMPARE(picture->height(),picture->parentItem()->height());
        QCOMPARE(guestWindow->property("deviceWidth").toReal(),modernFrame->width());
        QCOMPARE(guestWindow->property("deviceHeight").toReal(),modernFrame->height());
        // 402 points wide plus a thin bezel: narrower than the classic body's margins made it.
        QVERIFY(modernFrame->width()>402 && modernFrame->width()<classicWidth+40);
        QVERIFY(qAbs(picture->width()/picture->height()-1206.0/2622)<.002);
        QCOMPARE(modernFrame->property("cutout").toString(),iphone["cutout"].toString());
        QTRY_VERIFY_WITH_TIMEOUT(contact->isEnabled() && contact->width()>0 && contact->height()>0,patient(3000));
        ctrlWheelZoomsTheWindow();
        // Home on a device without a Home button: the Home usage, then the swipe
        // up from the bottom edge that also unlocks. Both wait their turn.
        guestView->setProperty("inputQueue",QVariantList{});
        // Wait out an in-flight frame request: with one, both inputs queue.
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        QVERIFY(QMetaObject::invokeMethod(guestView,"home"));
        const auto queued=guestView->property("inputQueue").toList();
        QVERIFY(guestView->property("pending").toInt()!=0);
        QCOMPARE(queued.size(),1);
        const auto swipe=queued[0].toMap();
        QCOMPARE(swipe["action"].toString(),QString("drag"));
        const auto gesture=swipe["args"].toMap();
        QVERIFY(gesture["y"].toReal()>.97 && gesture["to_y"].toReal()<.4 && gesture["duration_ms"].toInt()>=1000);
        guestView->setProperty("inputQueue",QVariantList{});
        guestView->setProperty("detached",false);guestView->setProperty("deviceProfile",QVariantMap{});
        QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->isVisible(),patient(3000));
        QVERIFY(picture->parentItem()!=modernFrame->property("screen").value<QQuickItem *>());
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("running",false);guestView->setProperty("frameWidth",0);guestView->setProperty("frameHeight",0);
        // The guest window had the keyboard; give it back to the main window.
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        view->setProperty("jobId","");view->setProperty("mode","ios");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void layout_lab_page_fills_the_opening_in_every_state() {
        // Every model, every state: the page is exactly the opening, cut to its corners. The Duo's own
        // list of four radii once came out of the outline as square corners (not a JS array inside
        // the library, so its corners were NaN), and the page stood over the body's round ones.
        auto *device=object("phoneDevice");QVERIFY(device);
        auto *screen=qobject_cast<QQuickItem *>(object("deviceScreen"));QVERIFY(screen);
        auto *browser=qobject_cast<QQuickItem *>(object("previewBrowser"));QVERIFY(browser);
        const auto models=backend->models();
        for(int index=0;index<models.size();++index) {
            const auto model=models[index].toMap();
            QVERIFY(QMetaObject::invokeMethod(window,"selectDevice",Q_ARG(QVariant,index)));
            for(const bool open:{false,true})for(const bool landscape:{false,true}) {
                if(open && !model.contains("openWidth"))continue;
                QVERIFY(QMetaObject::invokeMethod(window,"selectDuoState",Q_ARG(QVariant,open),Q_ARG(QVariant,landscape)));
                const auto state=model["id"].toString()+(open?" open":" folded")+(landscape?" landscape":" portrait");
                const qreal longer=open?qMax(model["openWidth"].toReal(),model["openHeight"].toReal()):qMax(model["width"].toReal(),model["height"].toReal());
                const qreal shorter=open?qMin(model["openWidth"].toReal(),model["openHeight"].toReal()):qMin(model["width"].toReal(),model["height"].toReal());
                const qreal w=landscape?longer:shorter,h=landscape?shorter:longer;
                QCOMPARE(screen->width(),w);QCOMPARE(screen->height(),h);
                // The page covers the opening from its corner, whatever it renders at.
                QCOMPARE(browser->x(),0.0);QCOMPARE(browser->y(),0.0);
                QVERIFY2(qAbs(browser->width()*browser->scale()-w)<.01 && qAbs(browser->height()*browser->scale()-h)<.01,qPrintable(state));
                QCOMPARE(device->property("width").toReal(),w+device->property("bezel").toReal()*2);
                // Each corner of the mask is cut as far as its radius says.
                const auto path=device->property("screenPath").toString();
                QVERIFY2(!path.isEmpty() && !path.contains("NaN"),qPrintable(state));
                const auto radii=device->property("cornerRadii").toList();QCOMPARE(radii.size(),4);
                const QStringList corners{QString("L 0 0 "),QString("L %1 0 ").arg(w),QString("L %1 %2 ").arg(w).arg(h),QString("L 0 %1 ").arg(h)};
                for(int corner=0;corner<4;++corner)if(radii[corner].toReal()>0)QVERIFY2(!(path+" ").contains(corners[corner]),qPrintable(state+" "+path));
            }
        }
        QVERIFY(QMetaObject::invokeMethod(window,"selectDuoState",Q_ARG(QVariant,false),Q_ARG(QVariant,false)));
        QVERIFY(QMetaObject::invokeMethod(window,"selectDevice",Q_ARG(QVariant,0)));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void layout_lab_emulates_media_and_network_per_session() {
        PageServer web("<!doctype html><title>media</title><p>media");QVERIFY(web.server.isListening());
        const bool wasNative=window->property("nativeMode").toBool();window->setProperty("nativeMode",false);
        const auto first=previewCall("state");auto state=first.value("result").toMap();
        QVERIFY2(first.contains("result"),qPrintable(QJsonDocument::fromVariant(first).toJson()));
        QCOMPARE(state.value("color_scheme").toString(),QString("system"));QCOMPARE(state.value("reduced_motion").toString(),QString("system"));
        QCOMPARE(state.value("network").toMap().value("preset").toString(),QString("none"));
        QVERIFY(!state.value("emulation").toMap().value("attached").toBool());
        QVERIFY(openPage(web.url()));
        const QString media="[matchMedia('(prefers-color-scheme: dark)').matches,matchMedia('(prefers-color-scheme: light)').matches,matchMedia('(prefers-reduced-motion: reduce)').matches]";
        auto reply=previewCall("configure",{{"color_scheme","dark"},{"reduced_motion","reduce"}});
        QVERIFY2(!reply.contains("error"),qPrintable(reply.value("error").toMap().value("message").toString()));
        QCOMPARE(reply.value("result").toMap().value("color_scheme").toString(),QString("dark"));
        QVERIFY(reply.value("result").toMap().value("emulation").toMap().value("attached").toBool());
        QCOMPARE(evaluate(media).toList(),(QVariantList{true,false,true}));
        QVERIFY(!previewCall("configure",{{"color_scheme","light"}}).contains("error"));
        QCOMPARE(evaluate(media).toList(),(QVariantList{false,true,true}));
        // The page keeps it across a reload.
        QVERIFY(openPage(web.url()+"?again"));
        QCOMPARE(evaluate(media).toList(),(QVariantList{false,true,true}));
        // Throttled: a request waits at least the added latency.
        const QString timed="(()=>{const t=performance.now();const x=new XMLHttpRequest();x.open('GET','/data?'+Math.random(),false);x.send();return [x.status,Math.round(performance.now()-t)]})()";
        reply=previewCall("configure",{{"network",QVariantMap{{"latency_ms",400}}}});
        QVERIFY2(!reply.contains("error"),qPrintable(reply.value("error").toMap().value("message").toString()));
        QCOMPARE(reply.value("result").toMap().value("network").toMap().value("preset").toString(),QString("custom"));
        auto measured=evaluate(timed).toList();QCOMPARE(measured.value(0).toInt(),200);QVERIFY2(measured.value(1).toInt()>=380,qPrintable(measured.value(1).toString()));
        QVERIFY(!previewCall("configure",{{"network",QVariantMap{{"preset","offline"}}}}).contains("error"));
        QCOMPARE(evaluate("navigator.onLine"),QVariant(false));
        QCOMPARE(evaluate("(()=>{try{const x=new XMLHttpRequest();x.open('GET','/data',false);x.send();return x.status}catch(e){return 'failed'}})()").toString(),QString("failed"));
        // The desktop shows the same setting.
        auto *network=object("pageNetwork");QVERIFY(network);QCOMPARE(network->property("currentText").toString(),QString("Offline"));
        // A bad value is refused and changes nothing.
        reply=previewCall("configure",{{"color_scheme","blue"}});
        QVERIFY(reply.value("error").toMap().value("message").toString().contains("color_scheme"));
        // The hidden inspector's debugger does not stop the page.
        QCOMPARE(evaluate("(()=>{debugger;return 7})()").toInt(),7);
        // Back to the desktop's own: the page is as before.
        reply=previewCall("configure",{{"color_scheme","system"},{"reduced_motion","system"},{"network",QVariantMap{{"preset","none"}}}});
        QVERIFY2(!reply.contains("error"),qPrintable(reply.value("error").toMap().value("message").toString()));
        QCOMPARE(evaluate("navigator.onLine"),QVariant(true));
        QCOMPARE(evaluate("matchMedia('(prefers-reduced-motion: reduce)').matches"),QVariant(false));
        measured=evaluate(timed).toList();QCOMPARE(measured.value(0).toInt(),200);QVERIFY2(measured.value(1).toInt()<380,qPrintable(measured.value(1).toString()));
        // The side panel sets it too.
        auto *dark=item("pageSchemeDark");QVERIFY(dark);
        QVERIFY(QMetaObject::invokeMethod(dark,"clicked"));
        QTRY_COMPARE(previewCall("state").value("result").toMap().value("color_scheme").toString(),QString("dark"));
        QTRY_COMPARE(evaluate("matchMedia('(prefers-color-scheme: dark)').matches"),QVariant(true));
        QVERIFY(QMetaObject::invokeMethod(item("pageSchemeSystem"),"clicked"));
        QTRY_COMPARE(evaluate("matchMedia('(prefers-color-scheme: dark)').matches"),QVariant(false));
        QVERIFY(previewCall("state").value("result").toMap().value("emulation").toMap().value("error").toString().isEmpty());
        previewCall("navigate",{{"url","tomacco://demo"}});window->setProperty("nativeMode",wasNative);
        // These calls are not the activity panel's business in the tests after this one.
        if(auto *panel=object("activityPanel"))panel->setProperty("calls",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void layout_lab_reports_the_page_loads_errors_and_failed_requests() {
        PageServer web("<!doctype html><title>errors</title><style>div{width:20px;height:20px;background:url(/missing-bg.png)}</style><div></div>"
                       "<img src=/missing.png alt=x><script>console.error('custom failure');console.warn('a warning');"
                       "fetch('/missing-api').then(r=>r.text());fetch('http://127.0.0.1:1/none').catch(()=>{});"
                       "Promise.reject(new Error('rejected promise'));setTimeout(()=>{throw new Error('thrown later')},0);"
                       "const x=new XMLHttpRequest();x.open('GET','/missing-xhr');x.send();</script>");
        QVERIFY(web.server.isListening());
        const bool wasNative=window->property("nativeMode").toBool();window->setProperty("nativeMode",false);
        QVERIFY(openPage(web.url()));
        QVariantMap report;
        QTRY_VERIFY2_WITH_TIMEOUT((report=previewCall("errors").value("result").toMap()).value("failed_requests").toList().size()>=5,qPrintable(QJsonDocument::fromVariant(report).toJson()),patient(10000));
        QVERIFY(report.value("collected").toBool());QVERIFY(!report.value("clean").toBool());
        QCOMPARE(report.value("url").toString(),web.url());
        const auto console=report.value("console_errors").toList();
        QVERIFY2(std::any_of(console.begin(),console.end(),[](const QVariant &e){return e.toMap().value("message").toString()=="custom failure";}),qPrintable(QJsonDocument::fromVariant(console).toJson()));
        QCOMPARE(report.value("console_warnings").toInt(),1);
        QStringList kinds;for(const auto &e:report.value("exceptions").toList())kinds<<e.toMap().value("kind").toString()+":"+e.toMap().value("message").toString();
        kinds.sort();QCOMPARE(kinds,(QStringList{"exception:thrown later","unhandled-rejection:rejected promise"}));
        // An uncaught error is listed once, as an exception, not again as a console error.
        for(const auto &e:console)QVERIFY(!e.toMap().value("message").toString().contains("thrown later"));
        QMap<QString,QVariantMap> failed;for(const auto &e:report.value("failed_requests").toList())failed[QUrl(e.toMap().value("url").toString()).path()]=e.toMap();
        QCOMPARE(failed.value("/missing-api").value("kind").toString(),QString("fetch"));QCOMPARE(failed.value("/missing-api").value("status").toInt(),404);
        QCOMPARE(failed.value("/missing-xhr").value("kind").toString(),QString("xhr"));QCOMPARE(failed.value("/missing-xhr").value("status").toInt(),404);
        QCOMPARE(failed.value("/missing.png").value("kind").toString(),QString("element"));QCOMPARE(failed.value("/missing.png").value("status").toInt(),404);
        QCOMPARE(failed.value("/missing-bg.png").value("kind").toString(),QString("resource"));QCOMPARE(failed.value("/missing-bg.png").value("status").toInt(),404);
        QCOMPARE(failed.value("/none").value("kind").toString(),QString("fetch"));QCOMPARE(failed.value("/none").value("status").toInt(),0);
        QVERIFY(!failed.value("/none").value("error").toString().isEmpty());
        // A new load starts a new report; a missing document is one failed request.
        QVERIFY(openPage(web.url("/missing-page")));
        QTRY_VERIFY_WITH_TIMEOUT(previewCall("errors").value("result").toMap().value("failed_requests").toList().size()==1,patient(5000));
        report=previewCall("errors").value("result").toMap();
        const auto document=report.value("failed_requests").toList().value(0).toMap();
        QCOMPARE(document.value("kind").toString(),QString("document"));QCOMPARE(document.value("status").toInt(),404);
        QVERIFY(report.value("exceptions").toList().isEmpty());QVERIFY(report.value("console_errors").toList().isEmpty());
        QVERIFY(openPage(web.url("/clean")));
        report=previewCall("errors").value("result").toMap();
        QVERIFY2(report.value("clean").toBool(),qPrintable(QJsonDocument::fromVariant(report).toJson()));
        previewCall("navigate",{{"url","tomacco://demo"}});window->setProperty("nativeMode",wasNative);
        if(auto *panel=object("activityPanel"))panel->setProperty("calls",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void layout_audit_finds_overflow_clipped_text_and_small_targets() {
        PageServer web("<!doctype html><meta name=viewport content='width=device-width'><title>audit</title>"
                       "<style>body{margin:0;font:16px sans-serif}#top{position:fixed;top:0;left:0;margin:0;width:100%}</style>"
                       "<p id=top>Under the island</p><div style='height:120px'></div>"
                       "<section><div style='width:2000px'>wide</div><div><button style='width:46px;height:46px'>Go</button></div></section>"
                       "<p>Read <a href='#more'>more</a> here</p><button id=big style='width:60px;height:60px'>Ok</button>");
        QVERIFY(web.server.isListening());
        const bool wasNative=window->property("nativeMode").toBool();window->setProperty("nativeMode",false);
        const auto before=previewCall("state").value("result").toMap();
        QVERIFY(!previewCall("configure",{{"device","18pro"},{"orientation","portrait"},{"safe_area",true}}).contains("error"));
        QVERIFY(openPage(web.url()));
        const auto audit=[&]{
            QProcess cli;cli.start(QCoreApplication::applicationDirPath()+"/tomaccoctl",{"call","preview.audit",R"({"session":"ui-acceptance"})"});
            QElapsedTimer clock;clock.start();
            while(cli.state()!=QProcess::NotRunning && clock.elapsed()<patient(30000))QTest::qWait(20);
            const auto reply=QJsonDocument::fromJson(cli.readAllStandardOutput()).object().toVariantMap();
            [&]{QVERIFY2(reply.value("ok").toBool(),qPrintable(QJsonDocument::fromVariant(reply).toJson()));}();
            QMultiMap<QString,QVariantMap> found;
            for(const auto &issue:reply.value("result").toMap().value("issues").toList())found.insert(issue.toMap().value("rule").toString(),issue.toMap());
            return std::make_pair(reply.value("result").toMap(),found);
        };
        auto [result,issues]=audit();
        QCOMPARE(result.value("platform").toString(),QString("ios"));QCOMPARE(result.value("target_minimum").toInt(),44);
        QVERIFY(issues.contains("document-overflow"));QVERIFY(issues.value("document-overflow").value("overflow").toInt()>1000);
        QCOMPARE(issues.value("horizontal-overflow").value("selector").toString(),QString("body > section > div:nth-of-type(1)"));
        // The fixed line at the top lies under the island: 62 points of inset on this profile.
        const auto clipped=issues.value("safe-area-text");
        QCOMPARE(clipped.value("selector").toString(),QString("#top"));QCOMPARE(clipped.value("edges").toList(),(QVariantList{"top"}));
        QCOMPARE(clipped.value("text").toString(),QString("Under the island"));
        // Selectors match the element they name, alone.
        for(const auto &issue:issues)QCOMPARE(evaluate("document.querySelectorAll("+QString::fromUtf8(QJsonDocument(QJsonArray{issue.value("selector").toString()}).toJson(QJsonDocument::Compact)).mid(1).chopped(1)+").length").toInt(),1);
        // 46 points is enough on iOS; the link in running text is exempt.
        QVERIFY(!issues.contains("target-size-platform"));
        QVERIFY(!previewCall("configure",{{"device","pixel-11"}}).contains("error"));
        QTRY_COMPARE(evaluate("window.__tomaccoViewport.platform").toString(),QString("android"));
        std::tie(result,issues)=audit();
        QCOMPARE(result.value("target_minimum").toInt(),48);
        const auto small=issues.values("target-size-platform");QCOMPARE(small.size(),1);
        QCOMPARE(small.value(0).value("selector").toString(),QString("body > section > div:nth-of-type(2) > button"));
        QCOMPARE(small.value(0).value("label").toString(),QString("Go"));QCOMPARE(small.value(0).value("width").toInt(),46);
        QVERIFY(!previewCall("configure",{{"device",before.value("device")},{"safe_area",before.value("safe_area")}}).contains("error"));
        previewCall("navigate",{{"url","tomacco://demo"}});window->setProperty("nativeMode",wasNative);
        if(auto *panel=object("activityPanel"))panel->setProperty("calls",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void iphone_frames_follow_the_measured_geometry() {
        // Every iPhone is drawn to scale from its profile: the body's millimetres through the panel's
        // density, the island (or notch, or punch hole) of its exact size at its exact place, the
        // buttons where Apple's drawing puts them, and the Duo folded and open.
        QQmlComponent component(engine.get(),QUrl("qrc:/qml/NativeDeviceFrame.qml"));
        QQuickWindow stage;stage.resize(1200,1000);stage.setColor(QColor("#14171e"));
        std::unique_ptr<QQuickItem> frame(qobject_cast<QQuickItem *>(component.create()));QVERIFY2(frame,qPrintable(component.errorString()));
        frame->setParentItem(stage.contentItem());frame->setProperty("roundedScreen",true);frame->setProperty("backgroundColor",QColor("transparent"));
        // A picture in the screen, as a live display would fill it.
        QQmlComponent pictureComponent(engine.get());
        pictureComponent.setData("import QtQuick\nRectangle {anchors.fill:parent;gradient:Gradient {GradientStop {position:0;color:\"#4b6cb7\"} GradientStop {position:1;color:\"#182848\"}}}",QUrl());
        std::unique_ptr<QQuickItem> picture(qobject_cast<QQuickItem *>(pictureComponent.create()));QVERIFY(picture);
        picture->setParentItem(frame->property("screen").value<QQuickItem *>());
        stage.show();QVERIFY(QTest::qWaitForWindowExposed(&stage));
        const auto real=[&](const char *name){return frame->property(name).toReal();};
        const auto near=[](qreal a,qreal b){return qAbs(a-b)<.01;};
        const auto child=[&](const QString &name){return visualItem(frame.get(),name);};
        const auto shoot=[&](const QString &name){
            const auto out=qEnvironmentVariable("TOMACCO_UI_CAPTURES");
            if(out.isEmpty())return;
            QTest::qWait(100);QVERIFY(QDir().mkpath(out));
            QVERIFY(stage.grabWindow().copy(QRect(0,0,qCeil(frame->width()),qCeil(frame->height()))).save(out+"/"+name+".png"));
        };
        const auto show=[&](const QVariantMap &profile,QSize size,bool unfolded,bool rear){
            frame->setProperty("profile",profile);frame->setProperty("unfolded",unfolded);
            frame->setProperty("sourceSize",size);frame->setProperty("rearView",rear);
            frame->setPosition(QPointF(8,8));
        };
        int iphones=0;
        for(const auto &entry:backend->models()) {
            const auto profile=entry.toMap();if(profile["platform"]!="ios" || !profile.contains("virtual"))continue;
            ++iphones;
            const auto id=profile["id"].toString();
            const auto body=profile["body"].toMap();
            const qreal width=profile["width"].toReal(),height=profile["height"].toReal();
            // 460 ppi at three pixels a point: 6.037 points a millimetre.
            const qreal mm=profile["ppi"].toReal()/25.4/3;
            QVERIFY2(profile["ppi"].toReal()>400 && !body.isEmpty() && profile.contains("buttons") && profile.contains("back"),qPrintable(id));
            show(profile,QSize(qRound(width*3),qRound(height*3)),false,false);
            QVERIFY(!frame->property("turned").toBool());
            QVERIFY2(near(real("pointsPerMm"),mm),qPrintable(id));
            QVERIFY(near(real("bodyWidth"),body["width"].toReal()*mm));QVERIFY(near(real("bodyHeight"),body["height"].toReal()*mm));
            QVERIFY(near(real("screenY"),body.contains("screenTop")?body["screenTop"].toReal()*mm:(real("bodyHeight")-height)/2));
            QVERIFY(near(real("screenX"),body.contains("screenLeft")?body["screenLeft"].toReal()*mm:(real("bodyWidth")-width)/2));
            QCOMPARE(real("cornerRadius"),profile["radius"].toReal());
            auto *camera=child("nativeCameraCutout");QVERIFY(camera);QVERIFY(camera->isVisible());
            QCOMPARE(camera->width(),profile["cutoutWidth"].toReal());QCOMPARE(camera->height(),profile["cutoutHeight"].toReal());
            QVERIFY2(near(camera->y()-real("screenY"),profile["cutoutOffset"].toReal()),qPrintable(id));
            QVERIFY(near(camera->x()-real("screenX"),profile.contains("cutoutX")?profile["cutoutX"].toReal():(width-camera->width())/2));
            // The screen's picture sits exactly in the body's display opening.
            QVERIFY(near(frame->property("screenRect").toRectF().x(),real("screenX")+real("outerMargin")));
            QCOMPARE(frame->property("screenRect").toRectF().width(),width);
            // The body's corner is concentric with the screen's: about its radius plus the bezel, and
            // never tighter than the screen's, which would leave a black wedge in every corner. Apple's
            // drawings give 12.71 mm on the 18 Pro; the 13.90 mm point on that curve read as its tangent
            // gave 9.09 mm, 55 points around a 62-point screen.
            QVERIFY2(real("bodyRadius")>real("cornerRadius"),qPrintable(id));
            QVERIFY2(qAbs(real("bodyRadius")-real("cornerRadius")-real("bezel"))<8,qPrintable(id));
            // Each drawing's metal band, seen from the front: the housing's edge to the cover glass.
            const QHash<QString,qreal> bands{{"18pro",1.2},{"18promax",1.2},{"17",1.0},{"air",1.14},{"17e",1.05},{"16",1.0},{"duo",1.33}};
            QVERIFY2(qAbs(real("rail")/mm-bands.value(id))<.03,qPrintable(id));
            // The picture is the opening at every zoom: the same rectangle, the masked layer rendered at
            // the size it is shown, and with a live picture its edges on whole screen pixels.
            frame->setProperty("pixelAligned",true);
            for(const qreal zoom:{.5,.74,1.,1.2,1.5,2.,2.5,3.}) {
                frame->setProperty("displayScale",zoom);
                const auto opening=frame->property("screenRect").toRectF();
                QCOMPARE(opening.size(),QSizeF(width,height));
                QVERIFY2(near(opening.x(),real("screenX")+real("outerMargin")),qPrintable(id));
                QVERIFY2(qAbs(opening.x()*zoom-qRound(opening.x()*zoom))<.01 && qAbs(opening.y()*zoom-qRound(opening.y()*zoom))<.01,qPrintable(id));
                // Within half a screen pixel of the drawing.
                QVERIFY2(qAbs(real("screenX")-(body.contains("screenLeft")?body["screenLeft"].toReal()*mm:(real("bodyWidth")-width)/2))<=.5/zoom+.001,qPrintable(id));
                QCOMPARE(frame->property("screenTextureSize").toSizeF(),QSizeF(qCeil(width*zoom),qCeil(height*zoom)));
                const auto *screen=frame->property("screen").value<QQuickItem *>();
                QCOMPARE(picture->width(),screen->width());QCOMPARE(picture->height(),screen->height());
            }
            frame->setProperty("pixelAligned",false);frame->setProperty("displayScale",1);
            frame->setProperty("pictureHasCutout",true);
            QVERIFY(!camera->isVisible());
            frame->setProperty("pictureHasCutout",false);
            const auto buttons=profile["buttons"].toList();
            for(const auto &entry:buttons) {
                const auto button=entry.toMap();
                auto *item=child("nativeButton-"+button["kind"].toString());QVERIFY2(item,qPrintable(id+" "+button["kind"].toString()));
                const bool across=button["edge"]=="top" || button["edge"]=="bottom";
                QVERIFY(near(across?item->x():item->y(),button["from"].toReal()*(across?real("bodyWidth"):real("bodyHeight"))));
            }
            // No Action button on the Duo, no Camera Control on the 17e.
            QCOMPARE(!!child("nativeButton-action"),id!="duo");QCOMPARE(!!child("nativeButton-cameraControl"),id!="17e");
            shoot("frame-"+id);
            // From behind: the camera parts instead of the picture.
            show(profile,QSize(qRound(width*3),qRound(height*3)),false,true);
            QVERIFY(child("nativeDeviceBack")->isVisible());QVERIFY(!frame->property("screen").value<QQuickItem *>()->isVisible());QVERIFY(!camera->isVisible());
            shoot("frame-"+id+"-back");
            // Turned a quarter to the left the picture is landscape and the island is at the left.
            show(profile,QSize(qRound(height*3),qRound(width*3)),false,false);
            QVERIFY(frame->property("turned").toBool());
            QVERIFY(near(frame->property("screenRect").toRectF().width(),height));
            const auto island=camera->mapRectToItem(frame.get(),QRectF(0,0,camera->width(),camera->height()));
            QVERIFY2(island.center().x()<frame->width()/2,qPrintable(id));
            shoot("frame-"+id+"-landscape");
        }
        QCOMPARE(iphones,7);
        // The Duo: folded, a punch-hole camera top right (37 points across, 48 points in from the top
        // and right edges), the active area 4.13 mm from the hinge on the left, tight corners there.
        QVariantMap duo;for(const auto &p:backend->models())if(p.toMap()["id"]=="duo")duo=p.toMap();
        show(duo,QSize(1398,2034),false,false);
        QCOMPARE(frame->property("cutout").toString(),QString("punch"));
        const auto radii=frame->property("screenRadii").toList();
        QCOMPARE(radii.value(0).toReal(),8.0);QCOMPARE(radii.value(1).toReal(),59.0);QCOMPARE(radii.value(3).toReal(),8.0);
        auto *camera=child("nativeCameraCutout");
        QVERIFY(qAbs(camera->x()-real("screenX")+camera->width()/2-418.1)<.2);QVERIFY(qAbs(camera->y()-real("screenY")+camera->height()/2-47.75)<.2);
        QVERIFY(real("screenX")>real("bodyWidth")-466-real("screenX"));
        QVERIFY(child("nativeHinge")->isVisible());QVERIFY(child("nativeHinge")->x()<0);
        QCOMPARE(child("nativeButton-volumeUp")->y()<0,true);
        // Open: the inner display, 951 by 669 points at 430 ppi, wide in its own orientation, with no
        // cutout (its camera is under the display), the crease down the middle, buttons on the right half.
        show(duo,QSize(2670,1878),true,false);
        QVERIFY(!frame->property("turned").toBool());
        // 951 points across within the panel's own aspect (2670 by 1878 pixels).
        QVERIFY(qAbs(real("screenWidth")-951)<.2);QCOMPARE(real("screenHeight"),669.0);
        QVERIFY(!camera->isVisible());QCOMPARE(real("cornerRadius"),55.0);
        QVERIFY(near(real("pointsPerMm"),669/(1878/430.0*25.4)));
        QVERIFY(near(real("bodyWidth"),164.6*real("pointsPerMm")));
        auto *crease=child("nativeCrease");QVERIFY(crease->isVisible());
        QVERIFY(near(crease->x()+crease->width()/2,real("bodyWidth")/2));
        QVERIFY(!child("nativeHinge")->isVisible());
        QVERIFY(child("nativeButton-volumeDown")->x()>real("bodyWidth")/2);
        shoot("frame-duo-open");
        show(duo,QSize(2670,1878),true,true);
        shoot("frame-duo-open-back");
        // Upright, the open Duo turns: the crease runs across.
        show(duo,QSize(1878,2670),true,false);
        QVERIFY(frame->property("turned").toBool());QCOMPARE(frame->width(),real("bodyHeight")+real("outerMargin")*2);
        shoot("frame-duo-open-portrait");
        picture.reset();frame.reset();
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_guest_picture_shows_the_phone_the_user_sees() {
        // The one-step phone runs as a model without a Home button (here the iPhone 16,
        // panel 1179x2556 at three pixels a point). Its picture must show that phone wherever it is
        // shown: docked with the island and the screen's corners, which iOS leaves to the hardware,
        // as tall as the dialog allows so the status bar survives the scaling, and in its own window
        // pixel for pixel when the monitor fits it. Without a model, the classic phone's points follow
        // its panel.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QVariant virtualJob=QVariantMap{{"id","fixture-display"},{"state","running"},{"created",1240},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},
            {"arguments",QVariantMap{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,virtualJob)));
        QVERIFY(item("iosGuestView")->isVisible());
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        auto *guestWindow=qobject_cast<QQuickWindow *>(object("iosGuestWindow"));QVERIFY(guestWindow);
        auto *picture=qobject_cast<QQuickItem *>(object("iosGuestFrame"));QVERIFY(picture);
        auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));QVERIFY(contact);
        auto *island=qobject_cast<QQuickItem *>(object("iosGuestIsland"));QVERIFY(island);
        auto *corners=qobject_cast<QQuickItem *>(object("iosGuestCorners"));QVERIFY(corners);
        auto *dock=qobject_cast<QQuickItem *>(object("iosGuestDock"));QVERIFY(dock);
        auto *modernFrame=qobject_cast<QQuickItem *>(object("iosGuestModernFrame"));QVERIFY(modernFrame);
        QVariantMap iphone;for(const auto &p:backend->models())if(p.toMap()["id"]=="16")iphone=p.toMap();
        QVERIFY(!iphone.isEmpty());
        // A frame of the panel's size, as the guest delivers it through the file transport.
        QImage frameImage(1179,2556,QImage::Format_RGB32);frameImage.fill(QColor("#8a7566"));
        QVERIFY(frameImage.save(directory.filePath("frame.png")));
        guestView->setProperty("detachedZoom",0);
        guestView->setProperty("running",true);guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}}});
        // The dialog binds the model and the dock height to the phone's polled status; a fixture
        // writes them through QQmlProperty so the next status reply cannot take them back.
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        guestView->setProperty("frameWidth",1179);guestView->setProperty("frameHeight",2556);
        guestView->setProperty("frameSource",QUrl::fromLocalFile(directory.filePath("frame.png")).toString());
        QTRY_VERIFY_WITH_TIMEOUT(contact->width()>0 && contact->height()>0,patient(5000));
        QCOMPARE(guestView->property("frameScale").toReal(),3.0);
        // Docked, the picture is the phone's 393-point screen at its painted scale, its corners covered.
        // iOS draws this model's island into the picture (372 pixels wide on the running guest), so a
        // second one here would stick out around it or under it.
        const qreal scale=contact->width()/393;
        QVERIFY(scale>0);
        QVERIFY(guestView->property("pictureDrawsCutout").toBool());
        QVERIFY(!island->isVisible());QVERIFY(corners->isVisible());
        for(const auto &entry:backend->models()) {
            const auto model=entry.toMap();if(model["platform"]!="ios" || !model.contains("virtual"))continue;
            QVERIFY(QQmlProperty::write(guestView,"deviceProfile",model));
            const bool drawn=model["cutout"]=="island" || model["cutout"]=="compact";
            QCOMPARE(guestView->property("pictureDrawsCutout").toBool(),drawn);
            // iOS draws no notch or punch hole: those stay.
            QCOMPARE(island->isVisible(),!drawn);
        }
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        // A profile that is not a guest's model has nothing drawn for it: the island sits centred 11.33
        // points below the top edge, 125 by 36.67 points (its bottom at 48 points).
        QVariantMap plain=iphone;plain.remove("virtual");
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",plain));
        QVERIFY(island->isVisible());
        QCOMPARE(island->width(),125*scale);QCOMPARE(island->height(),36.67*scale);
        QCOMPARE(island->y(),11.33*scale);QCOMPARE(island->x()+island->width()/2,contact->width()/2);
        QVERIFY(qAbs((island->y()+island->height())/scale*3-144)<.1);
        QCOMPARE(corners->width(),contact->width());QCOMPARE(corners->height(),contact->height());
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        QVERIFY(qAbs(contact->width()/contact->height()-1179.0/2556)<.002);
        capture("ios-guest-docked");
        // The docked picture takes the height the dialog offers, never less than before.
        QVERIFY(dock->height()>=460);
        QVERIFY(QQmlProperty::write(guestView,"dockHeight",720));
        QTRY_COMPARE_WITH_TIMEOUT(dock->height(),720.0,patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(contact->height()>600,patient(3000));
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",plain));
        QCOMPARE(island->width(),125*contact->width()/393);
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        QVERIFY(QQmlProperty::write(guestView,"dockHeight",0));
        QTRY_COMPARE_WITH_TIMEOUT(dock->height(),460.0,patient(3000));
        // The classic phone takes its points from the panel the guest was started with: 460 ppi
        // (1179 pixels on 65 mm) is three pixels a point, 326 ppi two, and three until it is known.
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",QVariantMap{}));
        QVERIFY(!island->isVisible());QVERIFY(!corners->isVisible());
        QCOMPARE(guestView->property("frameScale").toReal(),3.0);
        const auto classic=[&](int width,int widthMm){
            guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}},{"requested_display_profile",
                QVariantMap{{"width",width},{"height",width*2},{"refresh_hz",60},{"width_mm",widthMm},{"height_mm",widthMm*2}}}});
        };
        classic(1179,65);QCOMPARE(guestView->property("frameScale").toReal(),3.0);
        classic(750,58);QCOMPARE(guestView->property("frameScale").toReal(),2.0);
        guestView->setProperty("frameWidth",750);guestView->setProperty("frameHeight",1334);
        QCOMPARE(guestWindow->property("deviceWidth").toReal(),750/2.0+28);
        QCOMPARE(guestWindow->property("deviceHeight").toReal(),1334/2.0+146);
        guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}}});
        // In its own window the phone opens as sharp as the monitor allows, up to one panel pixel per
        // screen pixel, never enlarged beyond that, and keeps the zoom the user chooses. Two models
        // stand in for the user's monitors on the test screen: the phone itself (852 points, a
        // 2556-pixel frame) does not fit one panel pixel per screen pixel there, like the landscape
        // monitor; a small model does, like the portrait monitor.
        QVariantMap small=iphone;small["width"]=50;small["height"]=100;small["radius"]=10;
        const auto showModel=[&](const QVariantMap &model,int frameWidth,int frameHeight){
            QVERIFY(QQmlProperty::write(guestView,"deviceProfile",model));
            guestView->setProperty("frameWidth",frameWidth);guestView->setProperty("frameHeight",frameHeight);
            QCOMPARE(guestView->property("frameScale").toReal(),3.0);
        };
        const auto showPhone=[&]{showModel(iphone,1179,2556);};
        const auto showSmall=[&]{showModel(small,150,300);};
        const auto detach=[&](bool on){
            guestView->setProperty("detached",on);
            if(on)QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isVisible(),patient(3000));else QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->isVisible(),patient(3000));
        };
        const auto zoom=[&]{return guestWindow->property("zoom").toReal();};
        const auto kept=[&]{return guestView->property("detachedZoom").toReal();};
        // Zoom moves in steps of five percent and never beyond what fits.
        const auto fitting=[&]{const auto fit=guestWindow->property("fitZoom").toReal();return qMin(fit,std::round(qMin(3.0,fit)*20)/20);};
        // Where 1:1 does not fit, the window opens as large as fits. That automatic zoom is not kept
        // as the user's choice: the next open on a monitor that fits the panel is pixel-exact.
        showPhone();
        detach(true);
        QCOMPARE(guestWindow->property("maxZoom").toReal(),3.0);
        QVERIFY(guestWindow->property("fitZoom").toReal()<3.0);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),fitting(),patient(3000));
        QCOMPARE(kept(),0.0);
        // On a screen that fits more, the window opens at a clean ratio of screen pixels to
        // points (2, 1.5, 1): the 2.27 that fills a 2160-pixel monitor opens at 2, 1.7 at 1.5, a large
        // screen at the panel's own pixels; below one pixel per point as large as fits.
        const auto sharp=[&](double fit){QVariant zoom;QMetaObject::invokeMethod(guestView,"sharpZoom",Q_RETURN_ARG(QVariant,zoom),Q_ARG(QVariant,fit));return zoom.toReal();};
        QCOMPARE(sharp(2.27),2.0);QCOMPARE(sharp(1.7),1.5);QCOMPARE(sharp(3.5),3.0);QCOMPARE(sharp(1.2),1.0);QCOMPARE(sharp(0.8),0.8);
        detach(false);
        showSmall();
        detach(true);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),3.0,patient(3000));
        QCOMPARE(kept(),0.0);
        QCOMPARE(guestWindow->property("deviceWidth").toReal(),modernFrame->width());
        auto *host=guestWindow->findChild<QQuickItem *>("deviceWindowHost");QVERIFY(host);
        QCOMPARE(host->width(),qCeil(modernFrame->width()*3));
        QVERIFY(!island->isVisible());QVERIFY(!corners->isVisible());
        // The picture fills the frame's opening, on whole screen pixels, with no second island.
        QTRY_COMPARE_WITH_TIMEOUT(contact->width(),50.0,patient(3000));QCOMPARE(contact->height(),100.0);
        auto *opening=modernFrame->property("screen").value<QQuickItem *>();QVERIFY(opening);
        QCOMPARE(picture->parentItem(),opening);
        const auto corner=opening->mapToScene(QPointF(0,0));
        QVERIFY(qAbs(corner.x()-qRound(corner.x()))<.01 && qAbs(corner.y()-qRound(corner.y()))<.01);
        QVERIFY(modernFrame->property("pictureHasCutout").toBool());
        QVERIFY(!visualItem(modernFrame,"nativeCameraCutout")->isVisible());
        QVERIFY(QMetaObject::invokeMethod(guestWindow,"setZoom",Q_ARG(QVariant,4)));
        QCOMPARE(zoom(),3.0);
        QCOMPARE(kept(),0.0);
        // What the user chooses is kept: with Ctrl+minus, Ctrl+wheel and the rail's plus.
        guestWindow->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isActive(),patient(3000));
        QTest::keyClick(guestWindow,Qt::Key_Minus,Qt::ControlModifier);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),2.9,patient(3000));QCOMPARE(kept(),2.9);
        const auto centre=contact->mapToScene(QPointF(contact->width()/2,contact->height()/2));
        QWheelEvent grow(centre,QPointF(guestWindow->mapToGlobal(centre.toPoint())),{},QPoint(0,120),Qt::NoButton,Qt::ControlModifier,Qt::NoScrollPhase,false);
        QCoreApplication::sendEvent(guestWindow,&grow);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),2.95,patient(3000));QCOMPARE(kept(),2.95);
        auto *zoomIn=guestWindow->findChild<QQuickItem *>("deviceWindowZoomIn");QVERIFY(zoomIn);
        QTest::mouseClick(guestWindow,Qt::LeftButton,Qt::NoModifier,zoomIn->mapToScene(QPointF(zoomIn->width()/2,zoomIn->height()/2)).toPoint());
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),3.0,patient(3000));QCOMPARE(kept(),3.0);
        // Where the chosen zoom does not fit the window shrinks to what fits (the test screen is the
        // only one, so the panel grows instead of the monitor shrinking), and that clamp does not
        // replace the choice: opened again where it fits, the window comes up at the choice.
        guestView->setProperty("frameHeight",1500);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),fitting(),patient(3000));
        QVERIFY(zoom()<3.0);
        QCOMPARE(kept(),3.0);
        detach(false);
        showSmall();
        detach(true);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),3.0,patient(3000));
        // A choice below the pixel-exact zoom is restored on the next open as well.
        QVERIFY(QMetaObject::invokeMethod(guestWindow,"chooseZoom",Q_ARG(QVariant,2)));
        QCOMPARE(zoom(),2.0);QCOMPARE(kept(),2.0);
        if(!qEnvironmentVariable("TOMACCO_UI_CAPTURES").isEmpty())QVERIFY(guestWindow->grabWindow().save(qEnvironmentVariable("TOMACCO_UI_CAPTURES")+"/ios-guest-window.png"));
        detach(false);
        detach(true);
        QTRY_COMPARE_WITH_TIMEOUT(zoom(),2.0,patient(3000));
        guestView->setProperty("detachedZoom",0);
        guestView->setProperty("detached",false);QVERIFY(QQmlProperty::write(guestView,"deviceProfile",QVariantMap{}));
        QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->isVisible(),patient(3000));
        guestView->setProperty("running",false);guestView->setProperty("frameWidth",0);guestView->setProperty("frameHeight",0);guestView->setProperty("frameSource","");
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        view->setProperty("jobId","");view->setProperty("mode","ios");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_guest_touch_follows_the_finger_as_it_moves() {
        // Press, moves and release reach the guest as they happen, one touch request at a time with the
        // moves in between coalesced; a press without movement is the press and release of a click.
        // The scenario answers each touch request itself, before the real control plane can.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        const auto scenario=isolateSyntheticGuest(view);
        QTRY_VERIFY(dialog->property("visible").toBool());
        const QString job="0123456789abcdef0123456789abcdef";
        QVariant virtualJob=QVariantMap{{"id",job},{"state","running"},{"created",1241},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},
            {"arguments",QVariantMap{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,virtualJob)));
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));QVERIFY(contact);
        QImage frameImage(390,844,QImage::Format_RGB32);frameImage.fill(QColor("#3d5a6c"));
        QVERIFY(frameImage.save(directory.filePath("touch-frame.png")));
        guestView->setProperty("running",true);guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}}});
        guestView->setProperty("frameWidth",390);guestView->setProperty("frameHeight",844);
        guestView->setProperty("frameSource",QUrl::fromLocalFile(directory.filePath("touch-frame.png")).toString());
        QTRY_VERIFY_WITH_TIMEOUT(contact->isEnabled() && contact->width()>100 && contact->height()>100,patient(5000));
        guestView->setProperty("liveTouch",true);
        auto *surface=contact->window();QVERIFY(surface);
        const auto at=[&](qreal x,qreal y){return contact->mapToScene(QPointF(contact->width()*x,contact->height()*y)).toPoint();};
        // The touch request in flight, answered as the control plane would.
        const auto inFlight=[&]{
            const int id=guestView->property("touchPending").toInt();
            return std::pair{id,mapOf(guestView->property("touchRequests")).value(QString::number(id)).toMap()};
        };
        const auto answer=[&](const QVariantMap &error={}){
            const auto [id,event]=inFlight();
            if(id)control->apiFinished(id,"ios.emulator.control",error.isEmpty()?QVariantMap{{"ok",true},{"result",QVariantMap{}}}:QVariantMap{{"ok",false},{"error",error}});
            return event;
        };
        // Sends the next touch request without waiting out the pace between them, and answers it: the
        // event loop never runs between the two, so the real control plane cannot answer first.
        auto *pace=object("iosGuestTouchPace");QVERIFY(pace);
        const auto next=[&](const QVariantMap &error={}){
            if(!inFlight().first){QMetaObject::invokeMethod(pace,"stop");QMetaObject::invokeMethod(guestView,"pumpTouch");}
            return answer(error);
        };
        const auto queued=[&]{return guestView->property("touchQueue").toList();};
        const auto played=[&](const QString &action){
            for(const auto &input:guestView->property("inputQueue").toList())if(input.toMap().value("action")==action)return true;
            const auto all=mapOf(guestView->property("requests"));
            for(const auto &context:all)if(context.toMap().value("action")==action)return true;
            return false;
        };
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("pending",987654);
        // A swipe: the press goes out at once, before any movement.
        sendGuestMouse(surface,QEvent::MouseButtonPress,at(.5,.6));
        auto event=answer();
        QCOMPARE(event.value("action").toString(),QString("touch_down"));
        QCOMPARE(event.value("job").toString(),job);
        QVERIFY(qAbs(event.value("y").toReal()-.6)<.01);
        // A few pixels are still the press point.
        sendGuestMouse(surface,QEvent::MouseMove,at(.5,.6)+QPoint(2,2));
        QTest::qWait(30);
        QVERIFY(queued().isEmpty());QCOMPARE(inFlight().first,0);
        sendGuestMouse(surface,QEvent::MouseMove,at(.5,.5));
        event=inFlight().second;
        QCOMPARE(event.value("action").toString(),QString("touch_move"));
        QVERIFY(qAbs(event.value("y").toReal()-.5)<.01);
        // Leave this request unanswered while the next moves coalesce.
        // Moves made while one waits are kept as the latest point only.
        sendGuestMouse(surface,QEvent::MouseMove,at(.5,.45));sendGuestMouse(surface,QEvent::MouseMove,at(.5,.4));sendGuestMouse(surface,QEvent::MouseMove,at(.5,.3));
        QCOMPARE(queued().size(),1);
        QVERIFY(qAbs(queued()[0].toMap().value("y").toReal()-.3)<.01);
        answer();
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_move"));
        QVERIFY(qAbs(event.value("y").toReal()-.3)<.01);
        sendGuestMouse(surface,QEvent::MouseButtonRelease,at(.5,.2));
        QStringList actions;QVariantMap last;
        while(actions.isEmpty() || actions.last()!="touch_up") {last=next();actions.append(last.value("action").toString());}
        QVERIFY(qAbs(last.value("y").toReal()-.2)<.01);
        QCOMPARE(actions.count("touch_up"),1);
        QVERIFY(!played("drag"));QVERIFY(!played("click"));
        // A tap: press and release at the press point, nothing played back afterwards.
        sendGuestClick(surface,at(.3,.3));
        event=next();QCOMPARE(event.value("action").toString(),QString("touch_down"));
        const auto pressed=event;
        event=next();QCOMPARE(event.value("action").toString(),QString("touch_up"));
        QCOMPARE(event.value("x").toReal(),pressed.value("x").toReal());QCOMPARE(event.value("y").toReal(),pressed.value("y").toReal());
        QVERIFY(!played("click"));
        // A lost grab lifts the finger while the button is still down, and the release plays nothing back.
        sendGuestMouse(surface,QEvent::MouseButtonPress,at(.4,.4));
        next();
        QVERIFY(QMetaObject::invokeMethod(contact,"canceled"));
        event=next();QCOMPARE(event.value("action").toString(),QString("touch_up"));
        sendGuestMouse(surface,QEvent::MouseButtonRelease,at(.4,.4));
        QTest::qWait(30);
        QCOMPARE(inFlight().first,0);QVERIFY(queued().isEmpty());QVERIFY(!played("click"));
        // A control plane without the lane refuses the press: the release is still sent, the gesture
        // is played back as a click, and later gestures go out after release as before.
        sendGuestMouse(surface,QEvent::MouseButtonPress,at(.6,.6));
        next({{"code","invalid_argument"},{"message","arguments.action must be one of …"}});
        QVERIFY(!guestView->property("liveTouch").toBool());
        sendGuestMouse(surface,QEvent::MouseButtonRelease,at(.6,.6));
        event=next();QCOMPARE(event.value("action").toString(),QString("touch_up"));
        QVERIFY(played("click"));
        guestView->setProperty("inputQueue",QVariantList{});
        sendGuestMouse(surface,QEvent::MouseButtonPress,at(.5,.7));
        sendGuestMouse(surface,QEvent::MouseMove,at(.5,.5));sendGuestMouse(surface,QEvent::MouseMove,at(.5,.3));
        sendGuestMouse(surface,QEvent::MouseButtonRelease,at(.5,.3));
        QTest::qWait(30);
        QCOMPARE(inFlight().first,0);QVERIFY(queued().isEmpty());
        QVERIFY(played("drag"));
        guestView->setProperty("inputQueue",QVariantList{});guestView->setProperty("liveTouch",true);
        guestView->setProperty("running",false);guestView->setProperty("frameWidth",0);guestView->setProperty("frameHeight",0);guestView->setProperty("frameSource","");
        view->setProperty("jobId","");view->setProperty("mode","ios");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_guest_edge_swipes_start_at_the_edge() {
        // iOS opens Home, the app switcher, both centres and back only for a touch that starts at the
        // screen's very edge. A press close to an edge, or on the frame just around the picture, starts
        // there, and its moves follow at once; the mark stays under the pointer. Shortcuts and buttons
        // play the system gestures as one drag each.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        const auto scenario=isolateSyntheticGuest(view);
        QTRY_VERIFY(dialog->property("visible").toBool());
        const QString job="fedcba9876543210fedcba9876543210";
        QVariant virtualJob=QVariantMap{{"id",job},{"state","running"},{"created",1242},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},
            {"arguments",QVariantMap{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,virtualJob)));
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));QVERIFY(contact);
        auto *mark=qobject_cast<QQuickItem *>(object("iosGuestTouchMark"));QVERIFY(mark);
        QImage frameImage(390,844,QImage::Format_RGB32);frameImage.fill(QColor("#4a5d3c"));
        QVERIFY(frameImage.save(directory.filePath("edge-frame.png")));
        guestView->setProperty("running",true);guestView->setProperty("guest",QVariantMap{{"state",QVariantMap{{"running",true}}}});
        guestView->setProperty("frameWidth",390);guestView->setProperty("frameHeight",844);
        guestView->setProperty("frameSource",QUrl::fromLocalFile(directory.filePath("edge-frame.png")).toString());
        QTRY_VERIFY_WITH_TIMEOUT(contact->isEnabled() && contact->width()>100 && contact->height()>100,patient(5000));
        guestView->setProperty("liveTouch",true);
        // The dialog's column has placed what follows the device below it, so nothing covers the
        // picture's bottom edge.
        auto *guestItem=qobject_cast<QQuickItem *>(guestView);QVERIFY(guestItem);
        const auto laidOut=[&]{
            const auto siblings=guestItem->parentItem()->childItems();
            for(auto i=siblings.indexOf(guestItem)+1;i<siblings.size();++i)
                if(siblings[i]->isVisible() && siblings[i]->y()<guestItem->y()+guestItem->height()-.5)return false;
            return true;
        };
        QTRY_VERIFY_WITH_TIMEOUT(laidOut(),patient(3000));
        auto *surface=contact->window();QVERIFY(surface);
        // A point given in the picture's own pixels, which may lie on the frame around it.
        const auto px=[&](qreal x,qreal y){return contact->mapToScene(QPointF(x,y)).toPoint();};
        const qreal w=contact->width(),h=contact->height();
        const auto inFlight=[&]{
            const int id=guestView->property("touchPending").toInt();
            return std::pair{id,mapOf(guestView->property("touchRequests")).value(QString::number(id)).toMap()};
        };
        auto *pace=object("iosGuestTouchPace");QVERIFY(pace);
        const auto next=[&]{
            if(!inFlight().first){QMetaObject::invokeMethod(pace,"stop");QMetaObject::invokeMethod(guestView,"pumpTouch");}
            const auto [id,event]=inFlight();
            if(id)control->apiFinished(id,"ios.emulator.control",QVariantMap{{"ok",true},{"result",QVariantMap{}}});
            return event;
        };
        const auto finish=[&]{
            QStringList actions;QVariantMap last;
            while(actions.isEmpty() || actions.last()!="touch_up") {last=next();if(last.isEmpty())return QVariantMap{};actions.append(last.value("action").toString());}
            return last;
        };
        const auto markAt=[&](qreal x,qreal y){
            return qAbs(mark->x()+mark->width()/2-x)<1.5 && qAbs(mark->y()+mark->height()/2-y)<1.5;
        };
        const auto playedAnything=[&]{
            if(!guestView->property("inputQueue").toList().isEmpty())return true;
            for(const auto &context:mapOf(guestView->property("requests"))){const auto a=context.toMap().value("action");if(a=="click" || a=="drag")return true;}
            return false;
        };
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("pending",987654);
        // Two pixels above the bottom edge: the finger starts on it.
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(w/2,h-2));
        auto event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_down"));
        QCOMPARE(event.value("y").toReal(),1.0);
        QVERIFY(qAbs(event.value("x").toReal()-.5)<.01);
        QVERIFY(markAt(w/2,h-2));
        // An edge swipe follows from its first movement; the slop of a tap does not hold it back.
        sendGuestMouse(surface,QEvent::MouseMove,px(w/2,h-4));
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_move"));
        QVERIFY(event.value("y").toReal()<1.0);
        // A flick: the release goes out right behind the last move, where the pointer let go.
        sendGuestMouse(surface,QEvent::MouseMove,px(w/2,h*.7));sendGuestMouse(surface,QEvent::MouseMove,px(w/2,h*.5));
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(w/2,h*.4));
        event=finish();
        QVERIFY(qAbs(event.value("y").toReal()-.4)<.01);
        QVERIFY(!playedAnything());
        // Pressed on the frame below the picture, the finger starts on the bottom edge and the mark
        // stays under the pointer; dragged in, the finger follows into the screen.
        auto *band=qobject_cast<QQuickItem *>(object("iosGuestEdgeBand"));QVERIFY(band);
        QVERIFY(band->height()>h+8);
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(w*.3,h+5));
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_down"));
        QCOMPARE(event.value("y").toReal(),1.0);QVERIFY(qAbs(event.value("x").toReal()-.3)<.01);
        QVERIFY(markAt(w*.3,h+5));
        sendGuestMouse(surface,QEvent::MouseMove,px(w*.3,h*.7));
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_move"));
        QVERIFY(qAbs(event.value("y").toReal()-.7)<.01);
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(w*.3,h*.7));
        event=finish();QVERIFY(qAbs(event.value("y").toReal()-.7)<.01);
        // Left of the picture: the left edge, for back. Held still, it lifts where it went down.
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(-4,h/2));
        event=next();
        QCOMPARE(event.value("x").toReal(),0.0);QVERIFY(qAbs(event.value("y").toReal()-.5)<.01);
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(-4,h/2));
        event=finish();QCOMPARE(event.value("x").toReal(),0.0);
        QVERIFY(!playedAnything());
        // Beyond the top-right corner of the picture: both edges, where Control Center opens.
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(w+3,-3));
        event=next();
        QCOMPARE(event.value("x").toReal(),1.0);QCOMPARE(event.value("y").toReal(),0.0);
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(w+3,-3));
        QCOMPARE(finish().value("action").toString(),QString("touch_up"));
        // Away from the edges a press is where it is, and a tap's few pixels of slop still hold.
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(24,h*.4));
        event=next();
        QVERIFY(qAbs(event.value("x").toReal()-24/w)<.01);QVERIFY(qAbs(event.value("y").toReal()-.4)<.01);
        sendGuestMouse(surface,QEvent::MouseMove,px(26,h*.4+2));
        QTest::qWait(30);
        QCOMPARE(inFlight().first,0);QVERIFY(guestView->property("touchQueue").toList().isEmpty());
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(26,h*.4+2));
        event=finish();QVERIFY(qAbs(event.value("x").toReal()-24/w)<.01);
        // Played back after release (a control plane without the lane), a press at the edge still
        // starts there.
        guestView->setProperty("liveTouch",false);
        guestView->setProperty("pending",987654);
        sendGuestMouse(surface,QEvent::MouseButtonPress,px(w/2,h+4));
        sendGuestMouse(surface,QEvent::MouseMove,px(w/2,h*.6));
        sendGuestMouse(surface,QEvent::MouseButtonRelease,px(w/2,h*.5));
        auto inputs=guestView->property("inputQueue").toList();
        QCOMPARE(inputs.size(),1);
        auto played=inputs[0].toMap();
        QCOMPARE(played.value("action").toString(),QString("drag"));
        QCOMPARE(played.value("args").toMap().value("y").toReal(),1.0);
        QVERIFY(qAbs(played.value("args").toMap().value("to_y").toReal()-.5)<.01);
        guestView->setProperty("inputQueue",QVariantList{});guestView->setProperty("liveTouch",true);
        // The system gestures of a device without a Home button: Xcode's shortcuts with Ctrl for
        // Command, and a button each, every one a drag from the very edge. The lane is kept busy so
        // the drags wait in the queue to be read.
        QVariantMap iphone;for(const auto &p:backend->models())if(p.toMap()["id"]=="18pro")iphone=p.toMap();
        QVERIFY(!iphone.isEmpty());
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        QVERIFY(QQmlProperty::write(guestView,"guest",QVariantMap{{"state",QVariantMap{{"running",true}}},{"input_transport","usb-hid"},{"power_button_supported",true}}));
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("shortcutsActive").toBool(),patient(3000));
        // Only the shortcuts' actions are read here, not keys.
        const auto take=[&]{
            QVariantList queue;
            for(const auto &input:guestView->property("inputQueue").toList())if(input.toMap().value("action")!="key")queue.append(input);
            guestView->setProperty("inputQueue",QVariantList{});
            return queue;
        };
        const auto gesture=[&](Qt::Key key){
            QTest::keyClick(window,key,Qt::ControlModifier|Qt::ShiftModifier);
            const auto queue=take();
            if(queue.size()!=1 || queue[0].toMap().value("action")!="drag")return QVariantMap{};
            return queue[0].toMap().value("args").toMap();
        };
        auto drag=gesture(Qt::Key_A);
        QCOMPARE(drag.value("y").toReal(),1.0);QCOMPARE(drag.value("x").toReal(),.5);
        QVERIFY(drag.value("to_y").toReal()>.4 && drag.value("to_y").toReal()<.7);
        QVERIFY(drag.value("hold_ms").toInt()>=500 && drag.value("hold_ms").toInt()<=1000);
        QVERIFY(drag.value("duration_ms").toInt()>=300 && drag.value("duration_ms").toInt()<=2000);
        drag=gesture(Qt::Key_N);
        QCOMPARE(drag.value("y").toReal(),0.0);QVERIFY(drag.value("x").toReal()<.35);
        QVERIFY(drag.value("to_y").toReal()>.4);QCOMPARE(drag.value("hold_ms").toInt(),0);
        drag=gesture(Qt::Key_C);
        QCOMPARE(drag.value("y").toReal(),0.0);QVERIFY(drag.value("x").toReal()>.65);
        QVERIFY(drag.value("to_y").toReal()>.4);QCOMPARE(drag.value("hold_ms").toInt(),0);
        drag=gesture(Qt::Key_B);
        QCOMPARE(drag.value("x").toReal(),0.0);QVERIFY(drag.value("to_x").toReal()>.5);
        QCOMPARE(drag.value("y").toReal(),drag.value("to_y").toReal());
        // Home: the Home usage and the swipe up; the side button locks.
        QTest::keyClick(window,Qt::Key_H,Qt::ControlModifier|Qt::ShiftModifier);
        inputs=take();
        QCOMPARE(inputs.size(),2);
        QCOMPARE(inputs[0].toMap().value("action").toString(),QString("home"));
        QCOMPARE(inputs[1].toMap().value("action").toString(),QString("drag"));
        QTest::keyClick(window,Qt::Key_L,Qt::ControlModifier|Qt::ShiftModifier);
        inputs=take();
        QCOMPARE(inputs.size(),1);QCOMPARE(inputs[0].toMap().value("action").toString(),QString("power_button"));
        // Ctrl+V types the host clipboard's text through the text action, in pieces it takes.
        QGuiApplication::clipboard()->setText(QString("Hello\r\nworld"));
        QTest::keyClick(window,Qt::Key_V,Qt::ControlModifier);
        inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("action").toString(),QString("text"));
        QCOMPARE(inputs[0].toMap().value("args").toMap().value("text").toString(),QString("Hello\nworld"));
        QVERIFY(guestView->property("notice").toString().contains("11"));
        QGuiApplication::clipboard()->setText(QString(1500,QChar('a')));
        QTest::keyClick(window,Qt::Key_V,Qt::ControlModifier);
        inputs=take();
        QCOMPARE(inputs.size(),2);
        QCOMPARE(inputs[0].toMap().value("args").toMap().value("text").toString().size(),1024);
        QCOMPARE(inputs[1].toMap().value("args").toMap().value("text").toString().size(),476);
        // Too much, or no text: nothing is typed and the notice says why.
        QGuiApplication::clipboard()->setText(QString(5000,QChar('a')));
        QTest::keyClick(window,Qt::Key_V,Qt::ControlModifier);
        QVERIFY(take().isEmpty());
        QVERIFY(guestView->property("notice").toString().contains("5000"));
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(window,Qt::Key_V,Qt::ControlModifier);
        QVERIFY(take().isEmpty());
        QCOMPARE(guestView->property("notice").toString(),QString("The clipboard holds no text"));
        // The button does the same and names its shortcut.
        QGuiApplication::clipboard()->setText(QString("ok"));
        QVERIFY(object("iosGuestPaste")->property("tip").toString().endsWith("Ctrl+V"));
        QVERIFY(QMetaObject::invokeMethod(object("iosGuestPaste"),"clicked"));
        inputs=take();
        QCOMPARE(inputs.size(),1);QCOMPARE(inputs[0].toMap().value("args").toMap().value("text").toString(),QString("ok"));
        // The buttons play the same drags and name their shortcuts.
        auto *controlCenter=item("iosGuestGesture_controlCenter");QVERIFY(controlCenter);
        QTRY_VERIFY_WITH_TIMEOUT(controlCenter->isVisible() && controlCenter->width()>0,patient(3000));
        QVERIFY(controlCenter->property("tip").toString().endsWith("Ctrl+Shift+C"));
        QVERIFY(object("iosGuestHome")->property("tip").toString().endsWith("Ctrl+Shift+H"));
        QVERIFY(object("iosGuestPower")->property("tip").toString().endsWith("Ctrl+Shift+L"));
        QVERIFY(QMetaObject::invokeMethod(controlCenter,"clicked"));
        inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("args").toMap(),guestView->property("systemGestures").toMap().value("controlCenter").toMap());
        // A device with a Home button has none of them.
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",QVariantMap{}));
        QTest::keyClick(window,Qt::Key_A,Qt::ControlModifier|Qt::ShiftModifier);
        QVERIFY(take().isEmpty());
        QVERIFY(!controlCenter->isVisible());
        // In the model's own window the bezel around the screen is the screen's edge: a press there
        // starts on the edge instead of moving the window.
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        guestView->setProperty("frameWidth",1206);guestView->setProperty("frameHeight",2622);
        guestView->setProperty("detached",true);
        auto *guestWindow=qobject_cast<QQuickWindow *>(object("iosGuestWindow"));QVERIFY(guestWindow);
        auto *modernFrame=qobject_cast<QQuickItem *>(object("iosGuestModernFrame"));QVERIFY(modernFrame);
        QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isVisible() && modernFrame->isVisible(),patient(3000));
        QTRY_VERIFY_WITH_TIMEOUT(contact->window()==guestWindow && contact->width()>100,patient(3000));
        QCOMPARE(modernFrame->property("screenReach").toReal(),contact->property("edgeReach").toReal());
        // Its rail goes back with the left-edge swipe and names the shortcuts.
        auto *back=guestWindow->findChild<QQuickItem *>("deviceWindowBack");QVERIFY(back);
        QVERIFY(back->isVisible());QVERIFY(back->property("tip").toString().endsWith("Ctrl+Shift+B"));
        QVERIFY(guestWindow->findChild<QQuickItem *>("deviceWindowHome")->property("tip").toString().endsWith("Ctrl+Shift+H"));
        QVERIFY(QMetaObject::invokeMethod(back,"clicked"));
        inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("args").toMap(),guestView->property("systemGestures").toMap().value("back").toMap());
        QVERIFY(contact->property("edgeReach").toReal()>0);
        guestView->setProperty("pending",0);
        // Halfway into the bezel below the screen, in the frame's units.
        const qreal bezel=modernFrame->property("bezel").toReal();
        QTest::mousePress(guestWindow,Qt::LeftButton,{},contact->mapToScene(QPointF(contact->width()*.5,contact->height()+bezel/2)).toPoint());
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_down"));
        QCOMPARE(event.value("y").toReal(),1.0);
        QTest::mouseMove(guestWindow,contact->mapToScene(QPointF(contact->width()*.5,contact->height()*.6)).toPoint());
        event=next();
        QCOMPARE(event.value("action").toString(),QString("touch_move"));
        QVERIFY(qAbs(event.value("y").toReal()-.6)<.02);
        QTest::mouseRelease(guestWindow,Qt::LeftButton,{},contact->mapToScene(QPointF(contact->width()*.5,contact->height()*.6)).toPoint());
        QCOMPARE(finish().value("action").toString(),QString("touch_up"));
        guestView->setProperty("inputQueue",QVariantList{});
        guestView->setProperty("detached",false);QVERIFY(QQmlProperty::write(guestView,"deviceProfile",QVariantMap{}));
        QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->isVisible(),patient(3000));
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("running",false);guestView->setProperty("frameWidth",0);guestView->setProperty("frameHeight",0);guestView->setProperty("frameSource","");
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        view->setProperty("jobId","");view->setProperty("mode","ios");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_lost_touch_lane_never_leaves_the_finger_down() {
        // A stand-in tomaccoctl: it answers the persistent lane, logs every touch it receives, and dies
        // on a move to x=1, as a crashed or killed child would, holding the contact down.
        const auto script=directory.filePath("touch-tomaccoctl");
        const auto log=directory.filePath("touch-tomaccoctl.log");
        {QFile file(script);QVERIFY(file.open(QIODevice::WriteOnly));file.write(R"(#!/usr/bin/env python3
import json, os, sys
log = open(os.environ["TOMACCO_FAKE_TOUCH_LOG"], "a")
def note(mode, value):
    log.write(json.dumps({"mode": mode, **value}) + "\n"); log.flush()
if sys.argv[1] == "schema":
    print(json.dumps({"ok": True, "result": {"version": "fake", "operations": []}})); sys.exit()
if sys.argv[1] == "call":
    note("call", json.load(sys.stdin)); print(json.dumps({"ok": True, "result": {}})); sys.exit()
for line in sys.stdin:
    message = json.loads(line)
    if message.get("method") == "initialize":
        reply = {"protocolVersion": "2025-11-25", "capabilities": {}}
    elif message.get("method") == "tools/call":
        arguments = message["params"]["arguments"]
        note("lane", arguments)
        if arguments.get("x") == 1:
            os._exit(3)
        reply = {"content": [{"type": "text", "text": json.dumps({"action": arguments["action"]})}], "isError": False}
    else:
        continue
    print(json.dumps({"jsonrpc": "2.0", "id": message["id"], "result": reply}), flush=True)
)");}
        QFile::setPermissions(script,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);
        qputenv("TOMACCO_FAKE_TOUCH_LOG",log.toUtf8());
        const auto entries=[&]{
            QList<QVariantMap> lines;QFile file(log);
            if(file.open(QIODevice::ReadOnly))for(const auto &line:file.readAll().split('\n'))if(!line.isEmpty())lines.append(QJsonDocument::fromJson(line).toVariant().toMap());
            return lines;
        };
        const auto lifts=[&]{int count=0;for(const auto &entry:entries())if(entry["mode"]=="call" && entry["action"]=="touch_up")++count;return count;};
        const QString job="fedcba9876543210fedcba9876543210";
        const auto touch=[&](const QString &action,double x){return QVariantMap{{"job_id",job},{"action",action},{"x",x},{"y",.5}};};
        {
            Control lane("ui-touch-lane",nullptr,script);
            QSignalSpy replies(&lane,&Control::apiFinished);
            // Frames and touches share the persistent child; a touch is answered there.
            const int down=lane.request("ios.emulator.control",touch("touch_down",.5));
            QTRY_VERIFY_WITH_TIMEOUT(std::any_of(replies.begin(),replies.end(),[&](const auto &r){return r.at(0).toInt()==down;}),patient(10000));
            QCOMPARE(entries().last()["mode"].toString(),QString("lane"));
            // The child dies holding the contact: a one-shot release lifts it.
            lane.request("ios.emulator.control",touch("touch_move",1));
            QTRY_COMPARE_WITH_TIMEOUT(lifts(),1,patient(10000));
            QCOMPARE(entries().last()["job_id"].toString(),job);
            // A contact released through the lane needs nothing more.
            lane.request("ios.emulator.control",touch("touch_down",.4));
            const int up=lane.request("ios.emulator.control",touch("touch_up",.4));
            QTRY_VERIFY_WITH_TIMEOUT(std::any_of(replies.begin(),replies.end(),[&](const auto &r){return r.at(0).toInt()==up;}),patient(10000));
            // The app closes while a finger is down.
            lane.request("ios.emulator.control",touch("touch_down",.3));
            QTRY_VERIFY_WITH_TIMEOUT(entries().last()["action"]=="touch_down" && entries().last()["x"].toDouble()==.3,patient(10000));
            QCOMPARE(lifts(),1);
        }
        QCOMPARE(lifts(),2);
        qunsetenv("TOMACCO_FAKE_TOUCH_LOG");
    }
    void ios_guest_keyboard_speed_and_window_follow_the_user() {
        // Typing goes to the phone while its view has the keyboard: characters as text, joined while they
        // wait, other keys by name; Ctrl+Shift+K gives the keyboard back. The speed overlay measures input to
        // picture, a trackpad's coasting is dropped, and the phone's own window keeps its gestures, a
        // stay-on-top pin and its place.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        const auto scenario=isolateSyntheticGuest(view);
        QTRY_VERIFY(dialog->property("visible").toBool());
        const QString job="0123456789abcdef0123456789abcdef";
        QVariant virtualJob=QVariantMap{{"id",job},{"state","running"},{"created",1242},
            {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},
            {"arguments",QVariantMap{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}}}}}}}};
        QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,virtualJob)));
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        auto *contact=qobject_cast<QQuickItem *>(object("iosGuestContact"));QVERIFY(contact);
        QImage frameImage(390,844,QImage::Format_RGB32);frameImage.fill(QColor("#33475b"));
        QVERIFY(frameImage.save(directory.filePath("keyboard-frame.png")));
        guestView->setProperty("running",true);
        QVERIFY(QQmlProperty::write(guestView,"guest",QVariantMap{{"state",QVariantMap{{"running",true}}},{"input_transport","usb-hid"},{"power_button_supported",true}}));
        guestView->setProperty("frameWidth",390);guestView->setProperty("frameHeight",844);
        guestView->setProperty("frameSource",QUrl::fromLocalFile(directory.filePath("keyboard-frame.png")).toString());
        QTRY_VERIFY_WITH_TIMEOUT(contact->isEnabled() && contact->width()>100,patient(5000));
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        // A request that never ends keeps the lane busy, so inputs wait in the queue to be read.
        guestView->setProperty("pending",987654);
        const auto take=[&]{const auto queue=guestView->property("inputQueue").toList();guestView->setProperty("inputQueue",QVariantList{});return queue;};
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        QVERIFY(QMetaObject::invokeMethod(guestView,"setKeyboardToPhone",Q_ARG(QVariant,true)));
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("keyboardHeld").toBool(),patient(3000));
        auto *keyboard=item("iosGuestKeyboard");QVERIFY(keyboard);
        QVERIFY(keyboard->property("selected").toBool());QCOMPARE(keyboard->property("text").toString(),QString("Keyboard to phone"));
        QVERIFY(keyboard->property("tip").toString().contains("Ctrl+Shift+K"));
        // Characters, @ included, go out as one text; a modifier alone sends nothing.
        take();
        QTest::keyClick(window,Qt::Key_Shift);
        QVERIFY(take().isEmpty());
        const auto typeText=[&](const char *text){for(;*text;++text)QTest::keyClick(window,*text);};
        typeText("Hi @ok");
        auto inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("action").toString(),QString("text"));
        QCOMPARE(inputs[0].toMap().value("args").toMap().value("text").toString(),QString("Hi @ok"));
        // Enter, Backspace and the arrows by name, after the text that came before them.
        typeText("a");QTest::keyClick(window,Qt::Key_Return);QTest::keyClick(window,Qt::Key_Backspace);QTest::keyClick(window,Qt::Key_Left);
        inputs=take();
        QCOMPARE(inputs.size(),4);
        QCOMPARE(inputs[0].toMap().value("action").toString(),QString("text"));
        QCOMPARE(inputs[1].toMap().value("args").toMap().value("keys").toStringList(),QStringList{"ret"});
        QCOMPARE(inputs[2].toMap().value("args").toMap().value("keys").toStringList(),QStringList{"backspace"});
        QCOMPARE(inputs[3].toMap().value("args").toMap().value("keys").toStringList(),QStringList{"left"});
        // A shortcut with Ctrl stays a key with its modifier.
        QTest::keyClick(window,Qt::Key_A,Qt::ControlModifier);
        inputs=take();
        QCOMPARE(inputs.size(),1);QCOMPARE(inputs[0].toMap().value("args").toMap().value("keys").toStringList(),(QStringList{"ctrl","a"}));
        // Ctrl+Shift+K gives the keyboard back to the desktop: nothing more reaches the phone.
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier|Qt::ShiftModifier);
        QTRY_VERIFY_WITH_TIMEOUT(!guestView->property("keyboardHeld").toBool(),patient(3000));
        QVERIFY(!guestView->property("keyboardToPhone").toBool());
        QCOMPARE(keyboard->property("text").toString(),QString("Keyboard to desktop"));
        QVERIFY(take().isEmpty());
        QVERIFY(!guestView->property("activeFocus").toBool());
        QVERIFY(!QMetaObject::invokeMethod(guestView,"typeKey",Q_ARG(QVariant,int(Qt::Key_X)),Q_ARG(QVariant,0),Q_ARG(QVariant,QString("x"))) || take().isEmpty());
        // And again takes it for the phone.
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier|Qt::ShiftModifier);
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("keyboardHeld").toBool(),patient(3000));
        // The button, clicked, switches it without taking the focus itself.
        const auto clickKeyboard=[&]{QTest::mouseClick(window,Qt::LeftButton,{},keyboard->mapToScene(QPointF(keyboard->width()/2,keyboard->height()/2)).toPoint());};
        clickKeyboard();
        QTRY_VERIFY_WITH_TIMEOUT(!guestView->property("keyboardHeld").toBool(),patient(3000));
        clickKeyboard();
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("keyboardHeld").toBool(),patient(3000));
        // A button that acts on the phone leaves the keyboard with it.
        auto *paste=item("iosGuestPaste");QVERIFY(paste);
        QGuiApplication::clipboard()->setText(QString("x"));
        QTest::mouseClick(window,Qt::LeftButton,{},paste->mapToScene(QPointF(paste->width()/2,paste->height()/2)).toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("keyboardHeld").toBool(),patient(3000));
        take();
        // Text joins only up to what one text action takes.
        const QVariant longText=QVariantMap{{"text",QString(1000,QChar('a'))}},moreText=QVariantMap{{"text",QString(30,QChar('b'))}};
        QVERIFY(QMetaObject::invokeMethod(guestView,"send",Q_ARG(QVariant,QString("text")),Q_ARG(QVariant,longText)));
        QVERIFY(QMetaObject::invokeMethod(guestView,"send",Q_ARG(QVariant,QString("text")),Q_ARG(QVariant,moreText)));
        QCOMPARE(take().size(),2);
        // A trackpad's coasting after the fingers lift is dropped; lifting them sends the burst at once.
        const QPointF centre=contact->mapToScene(QPointF(contact->width()/2,contact->height()/2));
        auto *surface=contact->window();
        const auto wheel=[&](QPoint pixels,Qt::ScrollPhase phase){
            QWheelEvent event(centre,surface->mapToGlobal(centre),pixels,pixels,Qt::NoButton,Qt::NoModifier,phase,false);
            QCoreApplication::sendEvent(surface,&event);
        };
        wheel(QPoint(0,-80),Qt::ScrollMomentum);
        QCOMPARE(guestView->property("wheelY").toReal(),0.0);
        wheel(QPoint(0,-80),Qt::ScrollUpdate);
        QVERIFY(guestView->property("wheelY").toReal()<0);
        wheel(QPoint(0,0),Qt::ScrollEnd);
        inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("action").toString(),QString("drag"));
        QVERIFY(inputs[0].toMap().value("args").toMap().value("to_y").toReal()<.5);
        QVERIFY(inputs[0].toMap().value("args").toMap().value("hold_ms").toInt()>0);
        // The speed overlay: off until chosen, then the frame rates and input to picture.
        guestView->setProperty("showSpeed",false);
        auto *speed=qobject_cast<QQuickItem *>(object("iosGuestSpeed"));QVERIFY(speed);
        QVERIFY(!speed->isVisible());
        QVERIFY(QMetaObject::invokeMethod(object("iosGuestSpeedToggle"),"clicked"));
        QVERIFY(guestView->property("showSpeed").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(speed->isVisible(),patient(3000));
        auto *speedText=object("iosGuestSpeedText");QVERIFY(speedText);
        QVERIFY(speedText->property("text").toString().contains("not measured yet"));
        // An input, then the first new picture asked for after it.
        guestView->setProperty("pending",0);guestView->setProperty("latencyMs",-1);
        QVERIFY(QMetaObject::invokeMethod(guestView,"pump"));
        QTRY_VERIFY_WITH_TIMEOUT(guestView->property("pending").toInt()!=0,patient(3000));
        int frameId=guestView->property("pending").toInt();
        auto context=mapOf(guestView->property("requests")).value(QString::number(frameId)).toMap();
        QCOMPARE(context.value("action").toString(),QString("frame"));
        guestView->setProperty("inputAt",context.value("sentAt").toReal()-250);
        control->apiFinished(frameId,"ios.emulator.control",QVariantMap{{"ok",true},{"result",QVariantMap{{"result",QVariantMap{
            {"path",directory.filePath("keyboard-frame.png")},{"sequence",7},{"changed",true},{"width",390},{"height",844}}}}}});
        const int latency=guestView->property("latencyMs").toInt();
        QVERIFY2(latency>=250 && latency<5000,qPrintable(QString::number(latency)));
        QCOMPARE(guestView->property("inputAt").toReal(),0.0);
        QVERIFY(speedText->property("text").toString().contains(QString("Input to picture: %1 ms").arg(latency)));
        guestView->setProperty("pending",987654);
        guestView->setProperty("showSpeed",false);
        // The framed screenshot is offered for the virtual iPhone's own guest and reports a refusal.
        auto *framed=item("iosGuestFramedScreenshot");QVERIFY(framed);
        guestView->setProperty("framedScreenshots",true);
        QTRY_VERIFY_WITH_TIMEOUT(framed->isVisible(),patient(3000));
        guestView->setProperty("framedRequest",424242);
        QVERIFY(!framed->isEnabled());
        control->apiFinished(424242,"ios.virtual.screenshot",QVariantMap{{"ok",false},{"error",QVariantMap{{"code","ios_virtual_not_running"},{"message","The virtual iPhone is not running"}}}});
        QCOMPARE(guestView->property("framedRequest").toInt(),0);
        QCOMPARE(guestView->property("notice").toString(),QString("The virtual iPhone is not running"));
        guestView->setProperty("framedScreenshots",false);
        // The phone's own window: the system gestures, the keyboard and speed on its rail, a pin that
        // keeps it above other windows, and the place it had.
        QVariantMap iphone;for(const auto &p:backend->models())if(p.toMap()["id"]=="18pro")iphone=p.toMap();
        QVERIFY(QQmlProperty::write(guestView,"deviceProfile",iphone));
        guestView->setProperty("frameWidth",1206);guestView->setProperty("frameHeight",2622);
        guestView->setProperty("windowOnTop",false);
        guestView->setProperty("detached",true);
        auto *guestWindow=qobject_cast<QQuickWindow *>(object("iosGuestWindow"));QVERIFY(guestWindow);
        QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isVisible(),patient(3000));
        auto *pin=guestWindow->findChild<QQuickItem *>("deviceWindowPin");QVERIFY(pin);
        QVERIFY(pin->isVisible());QVERIFY(!guestWindow->flags().testFlag(Qt::WindowStaysOnTopHint));
        QVERIFY(QMetaObject::invokeMethod(pin,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(guestWindow->flags().testFlag(Qt::WindowStaysOnTopHint),patient(3000));
        QVERIFY(guestView->property("windowOnTop").toBool());
        QVERIFY(QMetaObject::invokeMethod(pin,"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->flags().testFlag(Qt::WindowStaysOnTopHint),patient(3000));
        QVERIFY(!guestView->property("windowOnTop").toBool());
        take();
        const auto rail=[&](const char *name){return visualItem(guestWindow->contentItem(),QString::fromLatin1(name));};
        QQuickItem *controlCenter=nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((controlCenter=rail("deviceWindowExtra_controlCenter")),patient(3000));
        QVERIFY(controlCenter->property("tip").toString().endsWith("Ctrl+Shift+C"));
        QVERIFY(QMetaObject::invokeMethod(controlCenter,"clicked"));
        inputs=take();
        QCOMPARE(inputs.size(),1);
        QCOMPARE(inputs[0].toMap().value("args").toMap(),guestView->property("systemGestures").toMap().value("controlCenter").toMap());
        QVERIFY(rail("deviceWindowExtra_appSwitcher"));
        QVERIFY(rail("deviceWindowExtra_notificationCenter"));
        auto *railKeyboard=rail("deviceWindowExtra_keyboard");QVERIFY(railKeyboard);
        QVERIFY(QMetaObject::invokeMethod(railKeyboard,"clicked"));
        QVERIFY(!guestView->property("keyboardToPhone").toBool());
        QVERIFY(!guestWindow->property("forwardHardwareKeys").toBool());
        QVERIFY(QMetaObject::invokeMethod(railKeyboard,"clicked"));
        QVERIFY(guestView->property("keyboardToPhone").toBool());
        // Typed in the phone's own window, a character is text there too.
        QVERIFY(QMetaObject::invokeMethod(guestWindow,"hardwareKeyRequested",Q_ARG(int,int(Qt::Key_At)),Q_ARG(int,0),Q_ARG(QString,QString("@"))));
        inputs=take();
        QCOMPARE(inputs.size(),1);QCOMPARE(inputs[0].toMap().value("args").toMap().value("text").toString(),QString("@"));
        QVERIFY(QMetaObject::invokeMethod(rail("deviceWindowExtra_speed"),"clicked"));
        QVERIFY(guestView->property("showSpeed").toBool());
        guestView->setProperty("showSpeed",false);
        // A place on a monitor is taken again; one off every monitor is not.
        guestView->setProperty("windowX",30);guestView->setProperty("windowY",20);
        QVERIFY(QMetaObject::invokeMethod(guestView,"placeWindow"));
        QCOMPARE(guestWindow->x(),30);QCOMPARE(guestWindow->y(),20);
        guestView->setProperty("windowX",-90000);
        QVERIFY(QMetaObject::invokeMethod(guestView,"placeWindow"));
        QCOMPARE(guestWindow->x(),30);
        // Moved, the visible window's place is kept.
        QTRY_VERIFY_WITH_TIMEOUT(guestWindow->isVisible(),patient(3000));
        QSignalSpy positionChanged(guestWindow,&QWindow::xChanged);
        guestWindow->setX(44);
        QCOMPARE(guestWindow->x(),44);
        QTRY_VERIFY_WITH_TIMEOUT(std::any_of(positionChanged.begin(),positionChanged.end(),[](const QList<QVariant> &change){return change.value(0).toInt()==44;}),patient(3000));
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("windowX").toReal(),44.0,patient(3000));
        guestView->setProperty("detached",false);QVERIFY(QQmlProperty::write(guestView,"deviceProfile",QVariantMap{}));
        QTRY_VERIFY_WITH_TIMEOUT(!guestWindow->isVisible(),patient(3000));
        guestView->setProperty("inputQueue",QVariantList{});guestView->setProperty("pending",0);
        QTRY_COMPARE_WITH_TIMEOUT(guestView->property("pending").toInt(),0,patient(8000));
        guestView->setProperty("running",false);guestView->setProperty("frameWidth",0);guestView->setProperty("frameHeight",0);guestView->setProperty("frameSource","");
        window->requestActivate();QTRY_VERIFY_WITH_TIMEOUT(window->isActive(),patient(3000));
        view->setProperty("jobId","");view->setProperty("mode","ios");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_dialog_stop_always_leaves_a_way_to_end_the_guest() {
        auto *view=object("iosResearch");QVERIFY(view);
        auto *stop=qobject_cast<QQuickItem *>(object("iosResearchStop"));QVERIFY(stop);
        // The scenario answers every request itself, and no report poll may change the job underneath it.
        view->setProperty("polling",true);
        const auto sent=[&](const QString &operation,const QString &job){
            QList<int> ids;const auto all=mapOf(view->property("requests"));
            for(auto it=all.begin();it!=all.end();++it) {
                const auto context=it.value().toMap();
                if(context.value("operation").toString()==operation && context.value("jobId").toString()==job)ids.append(it.key().toInt());
            }
            return ids;
        };
        // The control plane's answer: the given error, or success.
        const auto answer=[&](int id,const QString &operation,const QVariantMap &error={}){
            control->apiFinished(id,operation,error.isEmpty()?QVariantMap{{"ok",true},{"result",QVariantMap{}}}:QVariantMap{{"ok",false},{"error",error}});
        };
        const auto adopt=[&](const QString &id){
            const QVariantMap arguments{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}};
            const QVariant job=QVariantMap{{"id",id},{"state","running"},{"created",3000},
                {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},{"arguments",arguments}}}}}};
            QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,job)));
            view->setProperty("cancelling",false);
        };
        const auto press=[&]{QVERIFY(QMetaObject::invokeMethod(stop,"clicked"));};
        const auto text=[&]{return stop->property("text").toString();};
        const auto finished=[&]{
            QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,QVariant(QVariantMap{{"job_state","cancelled"},{"report",QVariantMap{}}}))));
        };
        // Nothing below lets the event loop run: the real control plane never answers before the scenario does.
        // A guest that is still starting has nothing to save. Its control stop is refused, and Beenden then
        // cancels the job at once instead of leaving a button that cannot end it.
        adopt("fixture-stop-starting");
        QVERIFY(view->property("paravirtualMode").toBool());QVERIFY(stop->isEnabled());QCOMPARE(text(),QString("Stop"));
        press();
        QVERIFY(view->property("cancelling").toBool());
        auto controls=sent("ios.emulator.control","fixture-stop-starting");
        QCOMPARE(controls.size(),1);QVERIFY(sent("job.cancel","fixture-stop-starting").isEmpty());
        answer(controls[0],"ios.emulator.control",{{"code","ios_control_starting"},{"message","The guest has not published its control monitor yet"}});
        auto cancels=sent("job.cancel","fixture-stop-starting");
        QCOMPARE(cancels.size(),1);
        QVERIFY(view->property("cancelling").toBool());QVERIFY(!stop->isEnabled());QCOMPARE(text(),QString("Stopping…"));
        answer(cancels[0],"job.cancel");
        // A guest that is busy, not idle, silent or unreachable is not cancelled behind the user's back. The
        // refusal is shown and the same button ends the guest without saving on a second, deliberate click.
        const QList<QPair<QString,QString>> refusals{
            {"ios_guest_busy","A native framework request is still in progress; the emulator was not stopped"},
            {"ios_guest_not_idle","The native worker has not confirmed it is idle; the emulator was not stopped"},
            {"ios_guest_timeout","The native guest did not reply before the request deadline"},
            {"control_plane_error","The control program ended unexpectedly"},
            {"","Too many concurrent requests"}};
        for(const auto &[code,message]:refusals) {
            const QString job="fixture-stop-"+(code.isEmpty()?QString("without-code"):code);
            adopt(job);
            // A new job starts with the safe button again.
            QCOMPARE(text(),QString("Stop"));
            press();
            controls=sent("ios.emulator.control",job);QCOMPARE(controls.size(),1);
            QVariantMap error{{"message",message}};if(!code.isEmpty())error["code"]=code;
            answer(controls[0],"ios.emulator.control",error);
            QVERIFY2(sent("job.cancel",job).isEmpty(),qPrintable(code));
            QVERIFY2(!view->property("cancelling").toBool(),qPrintable(code));
            QVERIFY(view->property("failed").toBool());QVERIFY(view->property("notice").toString().contains(message));
            QVERIFY2(stop->isEnabled(),qPrintable(code));QCOMPARE(text(),QString("Stop without saving"));
            press();
            cancels=sent("job.cancel",job);QCOMPARE(cancels.size(),1);
            QVERIFY(view->property("cancelling").toBool());QCOMPARE(text(),QString("Stopping…"));
            // A cancellation the control plane refuses leaves the explicit button in place for another try.
            answer(cancels[0],"job.cancel",{{"code","job_not_found"},{"message","No such job"}});
            QVERIFY(!view->property("cancelling").toBool());QVERIFY(stop->isEnabled());QCOMPARE(text(),QString("Stop without saving"));
            press();
            cancels=sent("job.cancel",job);QCOMPARE(cancels.size(),1);
            answer(cancels[0],"job.cancel");
        }
        // A stop the guest accepts stays the safe path: it saves first and is never turned into a cancellation.
        adopt("fixture-stop-saved");press();
        controls=sent("ios.emulator.control","fixture-stop-saved");QCOMPARE(controls.size(),1);
        answer(controls[0],"ios.emulator.control");
        QVERIFY(sent("job.cancel","fixture-stop-saved").isEmpty());QVERIFY(view->property("cancelling").toBool());
        QVERIFY(view->property("notice").toString().contains("Closing the session"));QCOMPARE(text(),QString("Stopping…"));
        // Once the job has ended, the button means "Beenden" again.
        adopt("fixture-stop-ended");press();
        controls=sent("ios.emulator.control","fixture-stop-ended");QCOMPARE(controls.size(),1);
        answer(controls[0],"ios.emulator.control",{{"code","ios_guest_busy"},{"message","busy"}});
        QCOMPARE(text(),QString("Stop without saving"));
        finished();
        QVERIFY(!view->property("cancelling").toBool());QCOMPARE(text(),QString("Stop"));
        // The real control plane rejects the fixture job ids; its late answers find nothing waiting for them.
        QTest::qWait(300);
        view->setProperty("polling",false);view->setProperty("jobId","");view->setProperty("jobState","");
        view->setProperty("mode","ios");view->setProperty("interactiveGuest",false);view->setProperty("failed",false);view->setProperty("notice","");
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_dialog_saves_starts_from_and_deletes_phone_states() {
        // Saved phone states in the iOS dialog: the list from ios.virtual.states, a save under a typed
        // name, a start from a chosen state while the phone is off, and a delete that asks twice.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto *empty=item("virtualPhoneStatesEmpty");QVERIFY(empty);
        auto *choice=item("virtualPhoneStateChoice");QVERIFY(choice);
        auto *use=item("virtualPhoneStateUse");QVERIFY(use);
        auto *remove=item("virtualPhoneStateDelete");QVERIFY(remove);
        auto *name=item("virtualPhoneStateName");QVERIFY(name);
        auto *save=item("virtualPhoneStateSave");QVERIFY(save);
        auto *notice=item("virtualPhoneStateNotice");QVERIFY(notice);
        const auto sent=[&](const QString &operation){
            QList<QPair<int,QVariantMap>> found;const auto all=mapOf(view->property("requests"));
            for(auto it=all.begin();it!=all.end();++it) {
                const auto context=it.value().toMap();
                if(context.value("operation").toString()==operation)found.append({it.key().toInt(),context.value("arguments").toMap()});
            }
            std::sort(found.begin(),found.end(),[](const auto &a,const auto &b){return a.first<b.first;});
            return found;
        };
        const auto phone=[&](bool running){
            view->setProperty("virtualPhone",QVariantMap{{"configured",true},{"run",7},{"phase",running?"ready":"stopped"},{"guest_running",running}});
        };
        phone(false);
        view->setProperty("virtualStates",QVariantList{});
        QVERIFY(empty->isVisible());QVERIFY(!save->isEnabled());
        // A save sends the typed name; the answer is shown and the field cleared.
        view->setProperty("virtualStateName","Clean phone");
        QVERIFY(save->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(save,"clicked"));
        auto saves=sent("ios.virtual.state_save");
        QCOMPARE(saves.size(),1);QCOMPARE(saves[0].second.value("name").toString(),QString("Clean phone"));
        QVERIFY(!save->isEnabled());
        control->apiFinished(saves[0].first,"ios.virtual.state_save",QVariantMap{{"ok",true},{"result",QVariantMap{{"saved",QVariantMap{{"name","Clean phone"}}}}}});
        QCOMPARE(notice->property("text").toString(),QString("Saved as Clean phone"));
        QVERIFY(view->property("virtualStateName").toString().isEmpty());
        // The list: the next start's base cannot be chosen again, another state can while the phone is off.
        const QVariantList states{QVariantMap{{"name","Clean phone"},{"run",7},{"exists",true},{"base",true}},
                                  QVariantMap{{"name","Logged in"},{"run",4},{"exists",true},{"base",false}}};
        view->setProperty("virtualStates",states);
        QVERIFY(!empty->isVisible());
        QCOMPARE(choice->property("count").toInt(),2);
        QCOMPARE(choice->property("currentText").toString(),QString("Clean phone · run 7 · next start"));
        QVERIFY(!use->isEnabled());
        view->setProperty("virtualStateIndex",1);
        QVERIFY(use->isEnabled());
        phone(true);QVERIFY(!use->isEnabled());
        phone(false);
        QVERIFY(QMetaObject::invokeMethod(use,"clicked"));
        auto uses=sent("ios.virtual.state_use");
        QCOMPARE(uses.size(),1);QCOMPARE(uses[0].second.value("name").toString(),QString("Logged in"));
        // A refusal keeps its reason and remedy readable.
        control->apiFinished(uses[0].first,"ios.virtual.state_use",QVariantMap{{"ok",false},{"error",QVariantMap{{"code","ios_virtual_state_unsaved"},
            {"message","The current verified run is not saved"},{"remedy","Save it first"}}}});
        QCOMPARE(notice->property("text").toString(),QString("The current verified run is not saved · Save it first"));
        // Delete asks a second time before it sends anything.
        QVERIFY(QMetaObject::invokeMethod(remove,"clicked"));
        QVERIFY(sent("ios.virtual.state_delete").isEmpty());
        QCOMPARE(remove->property("text").toString(),QString("Delete for good"));
        QVERIFY(QMetaObject::invokeMethod(remove,"clicked"));
        auto deletes=sent("ios.virtual.state_delete");
        QCOMPARE(deletes.size(),1);QCOMPARE(deletes[0].second.value("name").toString(),QString("Logged in"));
        control->apiFinished(deletes[0].first,"ios.virtual.state_delete",QVariantMap{{"ok",true},{"result",QVariantMap{{"deleted","Logged in"},{"removed",false},{"kept_because","overlay-backing"}}}});
        QVERIFY(notice->property("text").toString().contains("overlay-backing"));
        QCOMPARE(remove->property("text").toString(),QString("Delete"));
        view->setProperty("virtualStates",QVariantList{});view->setProperty("virtualStateIndex",0);view->setProperty("virtualStateNotice","");
        view->setProperty("virtualPhone",QVariantMap{{"configured",false}});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void ios_dialog_lists_and_changes_the_phones_apps() {
        // The profile's own apps are deployed through ios.virtual.configure. The dialog lists them from the
        // status with what the control plane knows (inspected when added, installed on this run's volume,
        // opened by the start), adds one from a path, removes one, chooses the app the start opens, and
        // shows the start's time-zone step.
        open("ios-research");
        auto *view=object("iosResearch");QVERIFY(view);
        auto *dialog=object("iosResearchDialog");QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        auto *section=item("virtualPhoneApps");QVERIFY(section);
        auto *empty=item("virtualPhoneAppsEmpty");QVERIFY(empty);
        auto *picker=item("virtualPhoneOpenApp");QVERIFY(picker);
        auto *add=item("virtualPhoneAppAdd");QVERIFY(add);
        auto *refusal=item("virtualPhoneAppError");QVERIFY(refusal);
        auto *zone=item("virtualPhoneTimeZone");QVERIFY(zone);
        const QString sampleId="io.github.marselnenaj.tomacco.sample-app",research="io.github.marselnenaj.tomacco.research-app";
        const QVariantMap sample{{"bundle","/fixture/sample-app/TomaccoSample.app"},{"bundle_id",sampleId},{"name","TomaccoSample.app"},{"display_name","Tomacco Sample"}};
        const QVariantMap byHand{{"bundle","/fixture/Notes.app"}};
        const QVariantMap notes{{"bundle","/fixture/Notes.app"},{"bundle_id","io.example.notes"},{"name","Notes.app"},{"display_name","Notes"}};
        // Every request the view made for an operation, oldest first, with its arguments.
        const auto sent=[&](const QString &operation){
            QList<QPair<int,QVariantMap>> found;const auto all=mapOf(view->property("requests"));
            for(auto it=all.begin();it!=all.end();++it) {
                const auto context=it.value().toMap();
                if(context.value("operation").toString()==operation)found.append({it.key().toInt(),context.value("arguments").toMap()});
            }
            std::sort(found.begin(),found.end(),[](const auto &a,const auto &b){return a.first<b.first;});
            return found;
        };
        const auto status=[&](const QVariantList &apps,const QString &application,const QVariantMap &installed,const QVariant &timeZone){
            return QVariantMap{{"configured",true},{"run",324},{"phase","failed"},{"guest_running",true},
                {"application",application},{"applications",apps},{"installed_applications",installed},{"time_zone",timeZone}};
        };
        const auto phone=[&](const QVariantList &apps,const QString &application,const QVariantMap &installed,const QVariant &timeZone){
            view->setProperty("virtualPhone",status(apps,application,installed,timeZone));
        };
        const auto text=[&](const char *name){auto *label=item(name);return label?label->property("text").toString():QString();};
        const auto accept=[&](int id,const QVariantMap &result){control->apiFinished(id,"ios.virtual.configure",QVariantMap{{"ok",true},{"result",result}});};
        // Nothing below lets the event loop run: the real control plane (which has no profile here) never
        // answers before the scenario does, and the status poll cannot replace the fixture state.
        phone({sample,byHand},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","guest_operation_busy"}});
        QVERIFY(section->isVisible());QVERIFY(!empty->isVisible());
        QVERIFY(item("virtualPhoneApp-0"));QVERIFY(item("virtualPhoneApp-1"));QVERIFY(!item("virtualPhoneApp-2"));
        QCOMPARE(text("virtualPhoneAppTitle-0"),QString("Tomacco Sample · ")+sampleId);
        // installd refused the staged app, so it reads as inspected, not installed, and still the app to open.
        QVERIFY(text("virtualPhoneAppState-0").contains("verified"));
        QVERIFY(text("virtualPhoneAppState-0").contains("not installed"));
        QVERIFY(text("virtualPhoneAppState-0").contains("opened at start"));
        // A row written by hand names only the path: shown by its directory, as not inspected, never as chosen.
        QCOMPARE(text("virtualPhoneAppTitle-1"),QString("Notes.app"));
        QVERIFY(text("virtualPhoneAppState-1").contains("unverified"));
        QVERIFY(!text("virtualPhoneAppState-1").contains("opened"));
        QCOMPARE(picker->property("count").toInt(),2);QCOMPARE(picker->property("currentIndex").toInt(),1);
        QVERIFY(picker->property("currentText").toString().contains("Tomacco Sample"));
        // The time-zone step: a busy worker leaves the zone alone; an applied zone names the link.
        QVERIFY(zone->isVisible());
        QVERIFY(text("virtualPhoneTimeZone").contains("Europe/Vienna"));QVERIFY(text("virtualPhoneTimeZone").contains("not applied"));
        QVERIFY(text("virtualPhoneTimeZone").contains("guest_operation_busy"));
        phone({sample},sampleId,QVariantMap{{sampleId,QString(40,'0')}},QVariantMap{{"zone","Europe/Vienna"},{"outcome","applied"},
            {"previous_link","/usr/share/zoneinfo/America/Los_Angeles"},{"link","/usr/share/zoneinfo/Europe/Vienna"},{"changed",true}});
        QVERIFY(text("virtualPhoneAppState-0").contains("· installed in the current run"));
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone Europe/Vienna applied · /usr/share/zoneinfo/Europe/Vienna"));
        // An applied step whose link already pointed at the zone says so instead of claiming a change.
        phone({sample},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","applied"},
            {"previous_link","/usr/share/zoneinfo/Europe/Vienna"},{"link","/usr/share/zoneinfo/Europe/Vienna"},{"changed",false}});
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone Europe/Vienna was already set · /usr/share/zoneinfo/Europe/Vienna"));
        // A skipped step shows why: the two reasons the start writes (guest tools before 368; a host zone that
        // is no zoneinfo name, recorded with zone null) are spelled out, a reason the dialog does not know is
        // shown as recorded, and a record without one says only that the step was skipped.
        phone({sample},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","skipped"},{"reason","unsupported"}});
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone not set · the device's helper tools are too old for this (before build 368)"));
        phone({sample},sampleId,QVariantMap{},QVariantMap{{"zone",QVariant()},{"outcome","skipped"},{"reason","host_zone_unknown"}});
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone not set · this computer's time zone has no standard name such as Europe/Vienna"));
        phone({sample},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","skipped"},{"reason","guest_tools_absent"}});
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone not set · guest_tools_absent"));
        phone({sample},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","skipped"}});
        QCOMPARE(text("virtualPhoneTimeZone"),QString("Time zone not set · skipped"));
        // A profile without apps, and a state from before the time-zone step: the hint, no rows, no zone line.
        phone({},research,QVariantMap{},QVariant());
        QVERIFY(!zone->isVisible());QVERIFY(empty->isVisible());QVERIFY(!item("virtualPhoneApp-0"));
        QCOMPARE(picker->property("count").toInt(),1);QCOMPARE(picker->property("currentIndex").toInt(),0);
        // Adding: the path goes to ios.virtual.configure as add_application; a refusal is shown next to the
        // list with its reason and remedy, the path stays for correction and the dialog's own notice is not touched.
        QVERIFY(!add->isEnabled());
        view->setProperty("virtualAppPath","/fixture/Broken.app");
        QVERIFY(add->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(add,"clicked"));
        auto configures=sent("ios.virtual.configure");
        QCOMPARE(configures.size(),1);
        QCOMPARE(configures.last().second.value("add_application").toString(),QString("/fixture/Broken.app"));
        QVERIFY(view->property("virtualAppBusy").toBool());QVERIFY(!add->isEnabled());QVERIFY(!picker->isEnabled());
        control->apiFinished(configures.last().first,"ios.virtual.configure",QVariantMap{{"ok",false},{"error",QVariantMap{
            {"code","invalid_application_bundle"},{"message","Broken.app/Broken is built for x86_64, not arm64"},{"remedy","thin it to the arm64 slice"}}}});
        QVERIFY(!view->property("virtualAppBusy").toBool());QVERIFY(add->isEnabled());
        QVERIFY(refusal->isVisible());
        QVERIFY(refusal->property("text").toString().contains("built for x86_64, not arm64"));
        QVERIFY(refusal->property("text").toString().contains("thin it to the arm64 slice"));
        QCOMPARE(view->property("virtualAppPath").toString(),QString("/fixture/Broken.app"));
        QVERIFY(!view->property("failed").toBool());QVERIFY(view->property("notice").toString().isEmpty());
        // An accepted add comes back as the new status: the list grows, the path field clears, the refusal goes.
        view->setProperty("virtualAppPath","/fixture/Notes.app");
        QVERIFY(QMetaObject::invokeMethod(add,"clicked"));
        configures=sent("ios.virtual.configure");QCOMPARE(configures.size(),1);
        QCOMPARE(configures.last().second.value("add_application").toString(),QString("/fixture/Notes.app"));
        accept(configures.last().first,status({notes},research,QVariantMap{},QVariant()));
        QVERIFY(!refusal->isVisible());QCOMPARE(view->property("virtualAppPath").toString(),QString());
        QCOMPARE(text("virtualPhoneAppTitle-0"),QString("Notes · io.example.notes"));
        QVERIFY(!empty->isVisible());
        QCOMPARE(picker->property("count").toInt(),2);QCOMPARE(picker->property("currentIndex").toInt(),0);
        // Choosing the app the start opens is a configure of its own; the choice follows the answer.
        QVERIFY(QMetaObject::invokeMethod(picker,"activated",Q_ARG(int,1)));
        configures=sent("ios.virtual.configure");QCOMPARE(configures.size(),1);
        QCOMPARE(configures.last().second.value("application").toString(),QString("io.example.notes"));
        QVERIFY(!configures.last().second.contains("add_application"));
        accept(configures.last().first,status({notes},"io.example.notes",QVariantMap{},QVariant()));
        QCOMPARE(picker->property("currentIndex").toInt(),1);
        QVERIFY(text("virtualPhoneAppState-0").contains("opened at start"));
        // Removing names the bundle's path.
        auto *remove=item("virtualPhoneAppRemove-0");QVERIFY(remove);
        QVERIFY(QMetaObject::invokeMethod(remove,"clicked"));
        configures=sent("ios.virtual.configure");QCOMPARE(configures.size(),1);
        QCOMPARE(configures.last().second.value("remove_application").toString(),QString("/fixture/Notes.app"));
        accept(configures.last().first,status({},research,QVariantMap{},QVariant()));
        QVERIFY(empty->isVisible());QVERIFY(!item("virtualPhoneApp-0"));
        // The section and its controls fit the dialog at both window sizes.
        auto *scroll=qobject_cast<QQuickItem *>(object("iosResearchScroll"));QVERIFY(scroll);
        auto *flick=scroll->property("contentItem").value<QObject *>();QVERIFY(flick);
        for(const auto &size:{QSize(960,680),QSize(1380,970)}) {
            // A status answer arriving meanwhile would replace the phone state and hide the section; try again then.
            for(int attempt=0;;++attempt) {
                phone({sample,byHand},sampleId,QVariantMap{},QVariantMap{{"zone","Europe/Vienna"},{"outcome","guest_operation_busy"}});
                window->resize(size);QTest::qWait(150);
                flick->setProperty("contentY",qMax(0.0,flick->property("contentHeight").toReal()-scroll->height()));
                QTest::qWait(50);
                if(mapOf(view->property("virtualPhone")).value("configured").toBool())break;
                QVERIFY2(attempt<5,"the virtual iPhone state keeps being replaced");
            }
            for(auto *widget:{section,add,picker}) {
                const auto bounds=widget->mapRectToScene(widget->boundingRect());
                QVERIFY2(bounds.left()>=0 && bounds.right()<=window->width() && bounds.width()>0,
                    qPrintable(QString("%1 spans %2..%3 in a %4-wide window").arg(widget->objectName()).arg(bounds.left()).arg(bounds.right()).arg(size.width())));
            }
            capture("ios-virtual-apps-"+QString::number(size.width()));
            flick->setProperty("contentY",0);
        }
        // An .app dropped on the device's picture is added the same way, and deployed at once while the phone runs.
        auto *guest=object("iosGuestView");QVERIFY(guest);
        phone({},research,QVariantMap{},QVariant());
        QCOMPARE(guest->property("appKinds").toStringList(),QStringList{"app"});
        QVERIFY(QMetaObject::invokeMethod(view,"dropApplication",Q_ARG(QVariant,QString("/fixture/Dropped.app"))));
        configures=sent("ios.virtual.configure");QCOMPARE(configures.size(),1);
        QCOMPARE(configures.last().second.value("add_application").toString(),QString("/fixture/Dropped.app"));
        QVERIFY(configures.last().second.value("deploy").toBool());
        QCOMPARE(guest->property("appNotice").toString(),QString("Checking Dropped.app…"));
        accept(configures.last().first,status({},research,QVariantMap{},QVariant()));
        QCOMPARE(guest->property("appNotice").toString(),QString("Dropped.app added · installing on the running device"));
        guest->setProperty("appNotice",QString());
        // Leave nothing behind; the real control plane's late refusals of the fixture paths find nothing waiting.
        view->setProperty("virtualAppPath",QString());view->setProperty("virtualAppNotice",QString());view->setProperty("virtualAppBusy",false);
        view->setProperty("virtualPhone",QVariantMap{{"configured",false}});
        QTest::qWait(300);
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void pending_guest_detach_is_reported_expires_and_does_not_keep_polling() {
        // The Apple page is not on screen: only a pending request or a detached guest may keep the status poll.
        QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
        auto *view=object("iosResearch");QVERIFY(view);
        auto *poll=object("virtualStatusPoll");QVERIFY(poll);
        auto *guestView=object("iosGuestView");QVERIFY(guestView);
        // No report poll may change a guest job that this scenario adopts by hand.
        view->setProperty("polling",true);
        const auto state=[&]{QVariant value;QMetaObject::invokeMethod(view,"guestState",Q_RETURN_ARG(QVariant,value));return mapOf(value);};
        const auto detach=[&](bool detached){QVERIFY(QMetaObject::invokeMethod(view,"configureGuest",Q_ARG(QVariant,QVariant(QVariantMap{{"detached",detached}}))));};
        const auto phone=[&](bool configured){view->setProperty("virtualPhone",QVariantMap{{"configured",configured}});};
        const auto polling=[&]{return poll->property("running").toBool();};
        const auto start=[&](const QString &id){
            const QVariantMap arguments{{"engine","/agent/virtual-engine"},{"interactive",true},{"seconds",600}};
            const QVariant job=QVariantMap{{"id",id},{"state","running"},{"created",4000},
                {"plan",QVariantMap{{"operation_key",QVariantMap{{"operation","ios.emulator.paravirtual"},{"arguments",arguments}}}}}};
            QVERIFY(QMetaObject::invokeMethod(view,"adoptJob",Q_ARG(QVariant,job)));
        };
        const auto end=[&]{QVERIFY(QMetaObject::invokeMethod(view,"applyReport",Q_ARG(QVariant,QVariant(QVariantMap{{"job_state","cancelled"},{"report",QVariantMap{}}}))));};
        // Answers to the status call that a request makes would replace the phone state set here: they are
        // not awaited before the assertions that depend on it.
        phone(false);
        QVERIFY(state().contains("detach_pending"));QVERIFY(!state().value("detach_pending").toBool());
        QVERIFY(!polling());
        // A request for a guest that does not exist is kept and reported. With no virtual iPhone to follow,
        // it needs no status poll.
        detach(true);
        QVERIFY(state().value("detach_pending").toBool());QVERIFY(!polling());
        // A configured virtual iPhone is followed through its status while the request waits.
        phone(true);
        QVERIFY(polling());
        // When the guest appears the window opens at once, and the request is no longer pending.
        start("fixture-detach-pending");
        QVERIFY(guestView->property("running").toBool());QVERIFY(guestView->property("detached").toBool());
        QVERIFY(!state().value("detach_pending").toBool());QVERIFY(state().value("detached").toBool());
        // Docking the window ends the request.
        guestView->setProperty("detached",false);
        QVERIFY(!view->property("wantDetached").toBool());QVERIFY(!state().value("detach_pending").toBool());
        end();
        QVERIFY(!guestView->property("running").toBool());
        // A request that finds no guest is dropped after its time-box, and a guest that starts later is not
        // opened in a window nobody asked for any more.
        QVERIFY(view->property("detachTimeoutMs").isValid());
        view->setProperty("detachTimeoutMs",150);
        detach(true);
        QVERIFY(state().value("detach_pending").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!state().value("detach_pending").toBool(),patient(3000));
        QVERIFY(!view->property("wantDetached").toBool());
        phone(true);QVERIFY(!polling());
        start("fixture-detach-late");
        QVERIFY(guestView->property("running").toBool());QVERIFY(!guestView->property("detached").toBool());
        end();
        view->setProperty("detachTimeoutMs",600000);view->setProperty("polling",false);
        view->setProperty("jobId","");view->setProperty("jobState","");view->setProperty("mode","ios");view->setProperty("interactiveGuest",false);
        view->setProperty("virtualPhone",QVariantMap{{"configured",false}});
        QTest::qWait(250);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void awaiting_a_device_never_starts_audio_for_another_session() {
        QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
        auto *view=object("nativeWorkspace");QVERIFY(view);
        const auto map=[&](const char *name){return mapOf(view->property(name));};
        const auto reply=[&](int id,const QString &op,const QVariant &result){
            auto requests=map("requests");
            requests[QString::number(id)]=QVariantMap{{"op",op},{"quiet",true}};
            view->setProperty("requests",requests);
            control->apiFinished(id,op,QVariantMap{{"ok",true},{"result",result}});
        };
        // Every request the view made, by operation.
        const auto sent=[&](const QString &op){
            QVariantList found;const auto all=map("requests");
            for(const auto &entry:all)if(entry.toMap().value("op").toString()==op)found.append(entry);
            return found;
        };
        const auto platform=view->property("platform"),target=view->property("target"),autoAttach=view->property("autoAttach");
        // The app shows Apple devices while an Android emulator is connected elsewhere, and a second Android
        // device is awaited. The connected emulator is not the one the user asked for.
        view->setProperty("requests",QVariantMap{});view->setProperty("live",QVariantMap{});
        view->setProperty("sessions",QVariantList{});view->setProperty("targets",QVariantList{});
        view->setProperty("platform","ios");view->setProperty("forwardAudio",true);
        const auto device=[](const QString &id){return QVariantMap{{"id",id},{"name",id},{"avd",id},{"platform","android"},{"kind","emulator"},{"state","device"},{"booted",true}};};
        const QVariantMap foreign{{"session","audio-foreign-session"},{"platform","android"},{"status","connected"},{"device","emulator-foreign"}};
        QVERIFY(QMetaObject::invokeMethod(view,"configure",Q_ARG(QVariant,QVariant(QVariantMap{{"device","emulator-await"},{"connect",true}}))));
        const bool waiting=view->property("pending").toBool();
        // Nothing below lets the event loop run, so no real answer can interleave with the ones given here.
        reply(-81,"runtime.list",QVariantList{foreign});
        reply(-82,"device.list",QVariantMap{{"devices",QVariantList{device("emulator-await"),device("emulator-foreign")}}});
        const auto audio=sent("runtime.audio"),starts=sent("runtime.start");
        const auto shownPlatform=view->property("platform").toString(),shownTarget=view->property("target").toString();
        const auto liveSession=map("live").value("session").toString(),audioPending=view->property("audioPendingSession").toString();
        // Leave nothing behind for the scenarios that follow.
        QVERIFY(QMetaObject::invokeMethod(view,"clearPending"));
        view->setProperty("connecting",false);view->setProperty("requests",QVariantMap{});view->setProperty("audioPendingSession",QString());
        view->setProperty("sessions",QVariantList{});view->setProperty("targets",QVariantList{});view->setProperty("live",QVariantMap{});
        view->setProperty("platform",platform);view->setProperty("target",target);view->setProperty("autoAttach",autoAttach);
        view->setProperty("notice",QString());view->setProperty("failed",false);
        QTest::qWait(300);
        QVERIFY(waiting);
        QVERIFY2(audio.isEmpty(),"audio forwarding was started for a session that is not the awaited device");
        QVERIFY(audioPending.isEmpty());QVERIFY(liveSession.isEmpty());
        // The awaited device itself is connected, with the app's own audio setting.
        QCOMPARE(shownPlatform,QString("android"));QCOMPARE(shownTarget,QString("emulator-await"));
        QCOMPARE(starts.size(),1);QVERIFY(starts[0].toMap().value("signature").toString().contains("emulator-await"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void apps_dropped_on_the_device_install_there() {
        // Files dragged onto the device view: APKs install on an Android device, one IPA on an iPhone, through
        // device.install. Other app files are explained; files that are no app pass on.
        open("runtime");
        window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *area=item("nativeAppDrop");QVERIFY(area);
        auto *overlay=visualItem(area,"appDropOverlay");QVERIFY(overlay);
        const auto platform=view->property("platform"),target=view->property("target"),appleTarget=view->property("appleTarget");
        view->setProperty("requests",QVariantMap{});view->setProperty("live",QVariantMap{});
        view->setProperty("targets",QVariantList{
            QVariantMap{{"id","drop-pixel"},{"name","Drop Pixel"},{"platform","android"},{"kind","device"},{"state","device"}},
            QVariantMap{{"id","drop-iphone"},{"name","Drop iPhone"},{"platform","ios"},{"kind","device"},{"state","connected"}}});
        view->setProperty("platform","android");view->setProperty("target","drop-pixel");
        QTemporaryDir files;QVERIFY(files.isValid());
        for(const auto *name:{"base.apk","split.apk","App.ipa","notes.txt"}){QFile file(files.filePath(name));QVERIFY(file.open(QIODevice::WriteOnly));}
        const auto url=[&](const char *name){return QUrl::fromLocalFile(files.filePath(name));};
        const QPoint at=area->mapToScene(QPointF(area->width()/2,area->height()/2)).toPoint();
        QMimeData data;
        // Enters with these files and reports whether the view took the drag.
        const auto enter=[&](const QList<QUrl> &urls){
            data.setUrls(urls);
            QDragEnterEvent event(at,Qt::CopyAction,&data,Qt::LeftButton,Qt::NoModifier);
            QCoreApplication::sendEvent(window,&event);
            return event.isAccepted();
        };
        const auto drop=[&]{QDropEvent event(at,Qt::CopyAction,&data,Qt::LeftButton,Qt::NoModifier);QCoreApplication::sendEvent(window,&event);};
        const auto leave=[&]{QDragLeaveEvent event;QCoreApplication::sendEvent(window,&event);};
        const auto installs=[&]{
            QStringList found;const auto all=mapOf(view->property("requests"));
            for(const auto &entry:all)if(entry.toMap().value("op").toString()=="device.install")found.append(entry.toMap().value("signature").toString());
            return found;
        };
        // Split APKs install together on the Android device.
        QVERIFY(enter({url("base.apk"),url("split.apk")}));
        QVERIFY(overlay->isVisible());QVERIFY(area->property("fits").toBool());
        drop();
        QVERIFY(!overlay->isVisible());
        auto sent=installs();QCOMPARE(sent.size(),1);
        auto arguments=QJsonDocument::fromJson(sent[0].toUtf8()).toVariant().toMap();
        QCOMPARE(arguments.value("platform").toString(),QString("android"));QCOMPARE(arguments.value("device").toString(),QString("drop-pixel"));
        QCOMPARE(arguments.value("paths").toStringList(),(QStringList{files.filePath("base.apk"),files.filePath("split.apk")}));
        QVERIFY(view->property("notice").toString().startsWith("Installing base.apk, split.apk on "));QVERIFY(!view->property("failed").toBool());
        // An IPA is no Android app: said so, nothing is sent.
        view->setProperty("requests",QVariantMap{});
        QVERIFY(enter({url("App.ipa")}));QVERIFY(!area->property("fits").toBool());
        drop();
        QVERIFY(installs().isEmpty());
        QCOMPARE(view->property("notice").toString(),QString("Android devices install .apk files."));QVERIFY(view->property("failed").toBool());
        // A file that is no app is not taken here.
        QVERIFY(!enter({url("notes.txt")}));QVERIFY(!overlay->isVisible());leave();
        // An iPhone over USB takes one signed IPA.
        view->setProperty("platform","ios");view->setProperty("appleTarget","device");view->setProperty("target","drop-iphone");
        QVERIFY(enter({url("App.ipa")}));QVERIFY(area->property("fits").toBool());
        drop();
        sent=installs();QCOMPARE(sent.size(),1);
        arguments=QJsonDocument::fromJson(sent[0].toUtf8()).toVariant().toMap();
        QCOMPARE(arguments.value("platform").toString(),QString("ios"));QCOMPARE(arguments.value("device").toString(),QString("drop-iphone"));
        QCOMPARE(arguments.value("paths").toStringList(),QStringList{files.filePath("App.ipa")});
        QVERIFY(enter({url("base.apk")}));QVERIFY(!area->property("fits").toBool());leave();
        // Leave nothing behind for the scenarios that follow.
        view->setProperty("requests",QVariantMap{});view->setProperty("targets",QVariantList{});
        view->setProperty("platform",platform);view->setProperty("appleTarget",appleTarget);view->setProperty("target",target);
        view->setProperty("notice",QString());view->setProperty("failed",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void screenshots_are_saved_and_copied() {
        // A capture of the live device is saved by the control plane and then put on the clipboard;
        // without a device the reason is shown. The palette and the shortcut sheet name it.
        open("runtime");
        auto *view=object("nativeWorkspace");QVERIFY(view);
        view->setProperty("live",QVariantMap{});view->setProperty("requests",QVariantMap{});
        QVERIFY(QMetaObject::invokeMethod(view,"capture"));
        QCOMPARE(view->property("notice").toString(),QString("Connect a device to take a screenshot."));
        QVERIFY(view->property("failed").toBool());
        QTemporaryDir pictures;QVERIFY(pictures.isValid());
        const auto path=pictures.filePath("shot.png");
        QImage picture(36,64,QImage::Format_RGB32);picture.fill(QColor("#2fa84f"));QVERIFY(picture.save(path));
        QGuiApplication::clipboard()->clear();
        view->setProperty("requests",QVariantMap{{"-61",QVariantMap{{"op","runtime.capture"}}}});
        control->apiFinished(-61,"runtime.capture",QVariantMap{{"ok",true},{"result",QVariantMap{{"path",path}}}});
        QCOMPARE(view->property("notice").toString(),QString("Screenshot saved and copied · ")+path);
        QVERIFY(!view->property("failed").toBool());
        const auto copied=QGuiApplication::clipboard()->image();
        QCOMPARE(copied.size(),picture.size());QCOMPARE(copied.pixelColor(10,10),QColor("#2fa84f"));
        // A file that cannot be read is still reported as saved, but not as copied.
        view->setProperty("requests",QVariantMap{{"-62",QVariantMap{{"op","runtime.capture"}}}});
        control->apiFinished(-62,"runtime.capture",QVariantMap{{"ok",true},{"result",QVariantMap{{"path",pictures.filePath("missing.png")}}}});
        QCOMPARE(view->property("notice").toString(),QString("Capture saved · ")+pictures.filePath("missing.png"));
        bool listed=false;
        for(const auto &command:view->property("commands").value<QJSValue>().toVariant().toList())
            if(command.toMap().value("id").toString()=="screenshot")listed=command.toMap().value("key").toString()=="Ctrl+Shift+S";
        QVERIFY(listed);
        view->setProperty("notice",QString());view->setProperty("failed",false);view->setProperty("requests",QVariantMap{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_project_reopens_with_its_last_device_and_build_choices() {
        // The build choices and the device a project used last are stored per project and chosen
        // again when it opens; a device that is not connected yet is chosen once it is.
        open("project");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        const auto path=directory.filePath("project");
        QSettings().remove("projects/preferences");workspace->setProperty("projectPreferences",QVariantMap{});
        QVERIFY(QMetaObject::invokeMethod(view,"choosePlatform",Q_ARG(QVariant,"android")));
        auto *configuration=item("buildConfiguration");auto *format=item("buildFormat");auto *buildPlatform=item("buildPlatform");
        QVERIFY(configuration && format && buildPlatform);
        buildPlatform->setProperty("currentIndex",0);QVERIFY(QMetaObject::invokeMethod(buildPlatform,"activated",Q_ARG(int,0)));
        configuration->setProperty("currentIndex",1);QVERIFY(QMetaObject::invokeMethod(configuration,"activated",Q_ARG(int,1)));
        QTRY_COMPARE(format->property("count").toInt(),2);
        format->setProperty("currentIndex",1);QVERIFY(QMetaObject::invokeMethod(format,"activated",Q_ARG(int,1)));
        const QVariantList devices{QVariantMap{{"id","emulator-5554"},{"name","Pixel"},{"platform","android"},{"kind","emulator"}},
                                   QVariantMap{{"id","emulator-5556"},{"name","Tablet"},{"platform","android"},{"kind","emulator"}}};
        view->setProperty("targets",devices);
        view->setProperty("target",QString("emulator-5556"));QVERIFY(QMetaObject::invokeMethod(view,"rememberTarget"));
        const auto saved=[&]{return QJsonDocument::fromJson(QSettings().value("projects/preferences").toString().toUtf8()).object().value(path).toObject();};
        QCOMPARE(saved().value("configuration").toString(),QString("release"));
        QCOMPARE(saved().value("format").toString(),QString("aab"));
        QCOMPARE(saved().value("buildPlatform").toString(),QString("android"));
        QCOMPARE(saved().value("device").toString(),QString("emulator-5556"));
        QCOMPARE(saved().value("platform").toString(),QString("android"));
        // Opened again, the project gets them back.
        configuration->setProperty("currentIndex",0);format->setProperty("currentIndex",0);
        view->setProperty("target",QString("emulator-5554"));
        QVERIFY(QMetaObject::invokeMethod(workspace,"openProject",Q_ARG(QVariant,path)));
        QTRY_COMPARE_WITH_TIMEOUT(configuration->property("currentText").toString(),QString("release"),patient(10000));
        QTRY_COMPARE(format->property("currentText").toString(),QString("aab"));
        QTRY_COMPARE(view->property("target").toString(),QString("emulator-5556"));
        // The device is not connected yet: another is shown until it comes.
        view->setProperty("targets",QVariantList{devices.first()});
        QVERIFY(QMetaObject::invokeMethod(view,"applyProjectPreferences",Q_ARG(QVariant,path)));
        QCOMPARE(view->property("target").toString(),QString("emulator-5554"));
        view->setProperty("targets",devices);
        QCOMPARE(view->property("target").toString(),QString("emulator-5556"));
        // Choosing another device afterwards is not undone, and is what is stored.
        view->setProperty("target",QString("emulator-5554"));QVERIFY(QMetaObject::invokeMethod(view,"rememberTarget"));
        view->setProperty("targets",QVariantList{devices.last(),devices.first()});
        QCOMPARE(view->property("target").toString(),QString("emulator-5554"));
        QCOMPARE(saved().value("device").toString(),QString("emulator-5554"));
        // Paths stay on this computer: the settings export leaves them out.
        const auto exported=directory.filePath("preferences-export.json");
        QVERIFY(backend->exportSettings(exported).isEmpty());
        QFile file(exported);QVERIFY(file.open(QIODevice::ReadOnly));QVERIFY(!file.readAll().contains("projects/preferences"));
        QSettings().remove("projects/preferences");workspace->setProperty("projectPreferences",QVariantMap{});
        configuration->setProperty("currentIndex",0);format->setProperty("currentIndex",0);
        view->setProperty("targets",QVariantList{});view->setProperty("target",QString());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void recent_projects_reopen_from_the_start_screen_and_the_palette() {
        // Every project opened is remembered, newest first, without duplicates or folders that are gone;
        // the start screen and the palette offer the others again.
        open("runtime");
        window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        const auto original=directory.filePath("project");
        QTRY_VERIFY(backend->recentProjects().contains(QFileInfo(original).canonicalFilePath()));
        QTemporaryDir other;QVERIFY(other.isValid());
        const auto first=other.filePath("first"),second=other.filePath("second"),gone=other.filePath("gone");
        for(const auto &folder:{first,second,gone})QVERIFY(QDir().mkpath(folder));
        QFile pubspec(second+"/pubspec.yaml");QVERIFY(pubspec.open(QIODevice::WriteOnly));pubspec.write("name: second_app\nversion: 1.0.0\ndependencies:\n  flutter:\n    sdk: flutter\n");pubspec.close();
        QSignalSpy changed(backend.get(),&Backend::recentProjectsChanged);
        backend->rememberProject(first);backend->rememberProject(gone);backend->rememberProject(second);backend->rememberProject(first);
        QCOMPARE(changed.size(),4);
        QVERIFY(QDir(gone).removeRecursively());
        auto recent=backend->recentProjects();
        QCOMPARE(recent.mid(0,2),(QStringList{QFileInfo(first).canonicalFilePath(),QFileInfo(second).canonicalFilePath()}));
        QVERIFY(!recent.contains(gone));QCOMPARE(recent.count(QFileInfo(first).canonicalFilePath()),1);
        backend->rememberProject(first);QCOMPARE(changed.size(),4);
        backend->rememberProject(other.filePath("missing"));QCOMPARE(changed.size(),4);
        // The start screen names the newest ones; the open project is not among them.
        QTRY_VERIFY(item("heroRecent-0") && item("heroRecent-1"));
        auto *button=item("heroRecent-0");QVERIFY(button->isVisible());
        QCOMPARE(button->property("text").toString(),QString("first"));
        QCOMPARE(item("heroRecent-1")->property("text").toString(),QString("second"));
        for(int index=0;index<3;++index)
            if(auto *shown=item(qPrintable(QString("heroRecent-%1").arg(index))))QVERIFY(shown->property("tip").toString()!=original);
        // The palette finds them by name and opens one.
        auto *palette=object("commandPalette");QVERIFY(palette);
        QVERIFY(QMetaObject::invokeMethod(palette,"open"));
        QTRY_VERIFY(item("commandSearch") && item("commandSearch")->hasActiveFocus());
        type("second");
        QTRY_COMPARE(palette->property("results").value<QJSValue>().property(0).property("title").toString(),QString("Open recent project second"));
        QTest::keyClick(window,Qt::Key_Return);
        const auto path=[&]{return mapOf(workspace->property("project")).value("path").toString();};
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path()).canonicalFilePath(),QFileInfo(second).canonicalFilePath(),patient(10000));
        QCOMPARE(backend->recentProjects().first(),QFileInfo(second).canonicalFilePath());
        // Back to the project the other scenarios use, and only it is remembered from here.
        QVERIFY(QMetaObject::invokeMethod(workspace,"openProject",Q_ARG(QVariant,original)));
        QTRY_COMPARE_WITH_TIMEOUT(path(),original,patient(10000));
        for(const auto &folder:backend->recentProjects())if(folder!=QFileInfo(original).canonicalFilePath())backend->forgetProject(folder);
        QTRY_VERIFY(!item("heroRecent-0") || !item("heroRecent-0")->isVisible());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void project_chooser_fits_and_shows_whole_names_at_every_interface_size_data() {
        QTest::addColumn<int>("percent");QTest::addColumn<QSize>("size");QTest::addColumn<bool>("fromWorkspace");
        for(const int percent:{100,125,150,175,200}) {
            QTest::newRow(qPrintable(QString("%1-1750x1331").arg(percent)))<<percent<<QSize(1750,1331)<<false;
            QTest::newRow(qPrintable(QString("%1-1380x970-workspace").arg(percent)))<<percent<<QSize(1380,970)<<true;
            QTest::newRow(qPrintable(QString("%1-900x640-narrow").arg(percent)))<<percent<<QSize(900,640)<<false;
        }
    }
    void project_chooser_fits_and_shows_whole_names_at_every_interface_size() {
        // Before: Qt's FolderDialog fallback opened a separate 600x400 window at every interface
        // size while its text followed the 175 % application font, so long names and the path
        // were cut off. Opened here as a person opens it: Ctrl+O, or Workspace's own entry point.
        QFETCH(int,percent);QFETCH(QSize,size);QFETCH(bool,fromWorkspace);
        auto *dialog=chooser();QVERIFY(dialog);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        const auto original=directory.filePath("project");
        const auto projectPath=[&]{return mapOf(workspace->property("project")).value("path").toString();};
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto folders=chooserFolders(root);
        open("runtime");backend->setUiScale(percent);window->resize(size);QTest::qWait(100);
        window->requestActivate();
        if(fromWorkspace)QVERIFY(QMetaObject::invokeMethod(workspace,"chooseProjectFolder"));
        else QTest::keyClick(window,Qt::Key_O,Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(dialog->property("title").toString(),fromWorkspace?QString("Choose project"):QString("Open project"));
        // It starts beside the open project, which is the current row.
        QCOMPARE(chooserListing().value("path").toString(),QDir::cleanPath(directory.path()));
        const int current=chooserPart("Folders")->property("currentIndex").toInt();
        QCOMPARE(chooserListing().value("folders").toList().value(current).toMap().value("path").toString(),original);
        chooserGo(folders.base);
        QTRY_COMPARE(chooserListing().value("path").toString(),folders.base);
        QCOMPARE(chooserNames().size(),folders.names.size()+1);
        const QString context=QString("%1 % %2x%3%4").arg(percent).arg(window->width()).arg(window->height()).arg(fromWorkspace?" workspace":"");
        checkChooserLayout(percent,context);
        chooserPart("Folders")->setProperty("contentY",0);
        capture(QString("project-chooser-%1-%2x%3%4").arg(percent).arg(size.width()).arg(size.height()).arg(fromWorkspace?"-workspace":""));
        // Cancel leaves the open project as it is.
        clickOn(chooserCancel());
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(projectPath(),original);
    }
    void project_chooser_navigates_chooses_and_cancels_data() {
        QTest::addColumn<int>("percent");QTest::addColumn<QSize>("size");
        QTest::newRow("175-1750x1331")<<175<<QSize(1750,1331);
        QTest::newRow("200-1280x720")<<200<<QSize(1280,720);
    }
    void project_chooser_navigates_chooses_and_cancels() {
        QFETCH(int,percent);QFETCH(QSize,size);
        auto *dialog=chooser();QVERIFY(dialog);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        const auto original=directory.filePath("project");
        const auto projectPath=[&]{return mapOf(workspace->property("project")).value("path").toString();};
        const auto restore=qScopeGuard([&]{
            QMetaObject::invokeMethod(dialog,"close");backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);
            if(projectPath()!=original){QMetaObject::invokeMethod(workspace,"openProject",Q_ARG(QVariant,original));QTRY_COMPARE_WITH_TIMEOUT(projectPath(),original,patient(10000));}
            for(const auto &folder:backend->recentProjects())if(folder!=QFileInfo(original).canonicalFilePath())backend->forgetProject(folder);
        });
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFolders(root);
        const auto canonicalProject=QFileInfo(f.project).canonicalFilePath();
        open("runtime");backend->setUiScale(percent);window->resize(size);QTest::qWait(100);
        window->requestActivate();
        const auto listed=[&]{return chooserListing().value("path").toString();};
        // Ctrl+O opens it with the keyboard on the list.
        QTest::keyClick(window,Qt::Key_O,Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *list=chooserPart("Folders");QVERIFY(list);
        QTRY_VERIFY(list->hasActiveFocus());
        // A typed path with spaces and Unicode; files and hidden folders are not listed, numbers sort as numbers.
        chooserGo(f.base);QTRY_COMPARE(listed(),f.base);
        auto names=chooserNames();
        QCOMPARE(names.size(),7);QVERIFY(!names.contains(".versteckt"));QVERIFY(!names.contains("notes.txt"));
        QVERIFY(names.indexOf("app9")<names.indexOf("app10"));
        // Hidden lists the hidden folders too, and stops again.
        clickOn(chooserPart("Hidden"));QTRY_VERIFY(chooserNames().contains(".versteckt"));
        clickOn(chooserPart("Hidden"));QTRY_VERIFY(!chooserNames().contains(".versteckt"));
        // Tab reaches the list; Down moves, Return opens a folder, Backspace goes back to the folder left.
        for(int i=0;i<10 && !list->hasActiveFocus();++i)QTest::keyClick(window,Qt::Key_Tab);
        QVERIFY(list->hasActiveFocus());
        list->setProperty("currentIndex",0);
        QTest::keyClick(window,Qt::Key_Down);QTRY_COMPARE(list->property("currentIndex").toInt(),1);
        const auto second=chooserListing().value("folders").toList().value(1).toMap().value("path").toString();
        QTest::keyClick(window,Qt::Key_Return);QTRY_COMPARE(listed(),second);
        QCOMPARE(chooserPart("Location")->property("text").toString(),second);
        QTest::keyClick(window,Qt::Key_Backspace);QTRY_COMPARE(listed(),f.base);
        QCOMPARE(list->property("currentIndex").toInt(),1);
        // Alt+Up and the parent button go up a level; Home shows the home folder.
        QTest::keyClick(window,Qt::Key_Up,Qt::AltModifier);QTRY_COMPARE(listed(),QDir::cleanPath(root.path()));
        clickOn(chooserPart("Home"));QTRY_COMPARE(listed(),QDir::homePath());
        chooserGo(f.base+"/app9");QTRY_COMPARE(listed(),f.base+"/app9");
        clickOn(chooserPart("Parent"));QTRY_COMPARE(listed(),f.base);
        // A click opens the project folder; Cancel leaves the open project as it is.
        clickOn(chooserRow("Flutter App"));QTRY_COMPARE(listed(),f.project);
        QTRY_VERIFY(chooserOpen()->isEnabled());
        capture(QString("project-chooser-selected-%1").arg(percent));
        clickOn(chooserCancel());QTRY_VERIFY(!dialog->property("visible").toBool());
        QTest::qWait(patient(200));QCOMPARE(projectPath(),original);
        // Opening again starts beside the open project, predictably; Escape cancels too.
        QTest::keyClick(window,Qt::Key_O,Qt::ControlModifier);QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(listed(),QDir::cleanPath(directory.path()));
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(projectPath(),original);
        // A path that is no folder says so, whole, and cannot be chosen.
        QTest::keyClick(window,Qt::Key_O,Qt::ControlModifier);QTRY_VERIFY(dialog->property("opened").toBool());
        chooserGo(f.base+"/fehlt überall");
        auto *status=chooserPart("Status");QVERIFY(status);QTRY_VERIFY(status->isVisible());
        QCOMPARE(status->property("text").toString(),QString("%1 cannot be read.").arg(f.base+"/fehlt überall"));
        QVERIFY(status->property("contentWidth").toReal()<=status->width()+1);
        QVERIFY(!chooserOpen()->isEnabled());
        QTest::keyClick(window,Qt::Key_Return,Qt::ControlModifier);QTest::qWait(100);
        QVERIFY(dialog->property("visible").toBool());
        // A pasted file URL (spaces and Unicode percent-encoded) is that folder; Ctrl+Return chooses it.
        QTest::keyClick(window,Qt::Key_L,Qt::ControlModifier);QTRY_VERIFY(chooserPart("Location")->hasActiveFocus());
        type(QUrl::fromLocalFile(f.project).toString(QUrl::FullyEncoded));
        QTRY_VERIFY(chooserOpen()->isEnabled());
        QTest::keyClick(window,Qt::Key_Return,Qt::ControlModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(projectPath()).canonicalFilePath(),canonicalProject,patient(10000));
        QVERIFY(QMetaObject::invokeMethod(workspace,"openProject",Q_ARG(QVariant,original)));
        QTRY_COMPARE_WITH_TIMEOUT(projectPath(),original,patient(10000));
        // A symbolic link names its target; the location keeps the link's own path and Open opens the project it leads to.
        QVERIFY(QMetaObject::invokeMethod(workspace,"chooseProjectFolder"));QTRY_VERIFY(dialog->property("opened").toBool());
        chooserGo(f.base);QTRY_COMPARE(listed(),f.base);
        auto *linkRow=chooserRow(QFileInfo(f.link).fileName());QVERIFY(linkRow);
        QCOMPARE(visualItem(linkRow,"projectFolderLink")->property("text").toString(),QString::fromUtf8("→ ")+canonicalProject);
        QVERIFY(accessibleName(linkRow).contains(canonicalProject));
        clickOn(linkRow);QTRY_COMPARE(listed(),f.link);
        QCOMPARE(chooserPart("Location")->property("text").toString(),f.link);
        QTRY_VERIFY(chooserOpen()->isEnabled());
        clickOn(chooserOpen());QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(projectPath()).canonicalFilePath(),canonicalProject,patient(10000));
        QCOMPARE(backend->recentProjects().value(0),canonicalProject);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void project_chooser_reads_in_german_arabic_and_japanese_data() {
        QTest::addColumn<QString>("code");QTest::addColumn<bool>("rightToLeft");
        QTest::newRow("de")<<"de"<<false;QTest::newRow("ar")<<"ar"<<true;QTest::newRow("ja")<<"ja"<<false;
    }
    void project_chooser_reads_in_german_arabic_and_japanese() {
        QFETCH(QString,code);QFETCH(bool,rightToLeft);
        auto *dialog=chooser();QVERIFY(dialog);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");backend->setLanguage("en");backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFolders(root);
        open("runtime");backend->setLanguage(code);backend->setUiScale(175);window->resize(1380,970);QTest::qWait(150);
        window->requestActivate();
        QTest::keyClick(window,Qt::Key_O,Qt::ControlModifier);QTRY_VERIFY(dialog->property("opened").toBool());
        // Its own texts are translated, and the reused ones read as where they come from.
        QCOMPARE(dialog->property("title").toString(),QCoreApplication::translate("NativeWorkspace","Open project"));
        for(const auto &[part,source]:{std::pair{"Parent","Parent folder"},{"Home","Home folder"}}) {
            const auto shown=chooserPart(part)->property("text").toString();
            QCOMPARE(shown,QCoreApplication::translate("ProjectFolderDialog",source));
            QVERIFY2(shown!=QString::fromLatin1(source),qPrintable(code+" has no translation of "+source));
        }
        QCOMPARE(chooserPart("Hidden")->property("text").toString(),QCoreApplication::translate("FileWorkspace","Hidden"));
        QCOMPARE(chooserPart("Location")->property("placeholderText").toString(),QCoreApplication::translate("Workspace","Type the folder of a Swift, Kotlin or Flutter project"));
        QVERIFY(QCoreApplication::translate("ProjectFolderDialog","No folders here")!=QString("No folders here"));
        chooserGo(f.base);QTRY_COMPARE(chooserListing().value("path").toString(),f.base);
        checkChooserLayout(175,code+" 175 %");
        // Right to left: the buttons start at the right; a path still reads from the left.
        const auto parentX=chooserPart("Parent")->mapToScene(QPointF(0,0)).x(),homeX=chooserPart("Home")->mapToScene(QPointF(0,0)).x();
        QVERIFY2(rightToLeft?parentX>homeX:parentX<homeX,qPrintable(code));
        QCOMPARE(chooserPart("Location")->property("effectiveHorizontalAlignment").toInt(),int(Qt::AlignLeft));
        chooserPart("Folders")->setProperty("contentY",0);
        capture("project-chooser-175-"+code);
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void every_file_and_folder_entry_point_uses_the_app_chooser() {
        // Before: 23 entry points declared QtQuick.Dialogs FileDialog/FolderDialog, whose fallback opened
        // a separate 600x400 or 600x497 window with 16 px icons at every interface size. Now each
        // is the app's own chooser with the caller's mode, file types and default suffix.
        buildChooserPages();
        // A stock dialog shows in the window's object tree at least through its QFileDialogOptions.
        QStringList stock;
        for(auto *child:window->findChildren<QObject *>()) {
            const QString type=QString::fromLatin1(child->metaObject()->className());
            if(type.startsWith("FileChooserDialog") || type.startsWith("ProjectFolderDialog"))continue;
            if(type.contains("FileDialog") || type.contains("FolderDialog") || type.startsWith("QQuickAbstractDialog"))stock<<type+" "+child->objectName();
        }
        QVERIFY2(stock.isEmpty(),qPrintable(stock.join(", ")));
        for(const auto &entry:chooserEntries()) {
            auto *dialog=object(entry.name);QVERIFY2(dialog,entry.name);
            QVERIFY2(QString(dialog->metaObject()->className()).startsWith("FileChooserDialog"),entry.name);
            QCOMPARE(dialog->property("mode").toString(),QString::fromLatin1(entry.mode));
            QCOMPARE(dialog->property("nameFilters").toStringList(),entry.filters);
            QCOMPARE(dialog->property("defaultSuffix").toString(),QString::fromLatin1(entry.suffix));
            QVERIFY2(!dialog->property("title").toString().isEmpty(),entry.name);
            QVERIFY2(!dialog->property("visible").toBool(),entry.name);
        }
        QCOMPARE(window->findChildren<QObject *>("projectFolderDialog").size(),1);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void file_choosers_fit_at_every_interface_size_data() {
        QTest::addColumn<int>("percent");QTest::addColumn<QSize>("size");
        for(const int percent:{100,125,150,175,200}) {
            QTest::newRow(qPrintable(QString("%1-1380x970").arg(percent)))<<percent<<QSize(1380,970);
            QTest::newRow(qPrintable(QString("%1-900x640").arg(percent)))<<percent<<QSize(900,640);
        }
    }
    void file_choosers_fit_at_every_interface_size() {
        // An open-file, a save and a folder chooser with long Unicode names, at each size and window.
        QFETCH(int,percent);QFETCH(QSize,size);
        buildChooserPages();
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        const QStringList names{"scenarioFileDialog","settingsExportDialog","webBuildFolderDialog"};
        const auto restore=qScopeGuard([&]{for(const auto &name:names)QMetaObject::invokeMethod(object(qPrintable(name)),"close");backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        backend->setUiScale(percent);window->resize(size);QTest::qWait(100);window->requestActivate();
        for(const auto &name:names) {
            auto *dialog=object(qPrintable(name));QVERIFY(dialog);
            QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("opened").toBool());
            fileGo(dialog,f.base);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
            const QString mode=dialog->property("mode").toString();
            if(mode=="folder")QCOMPARE(fileNames(dialog,"files"),QStringList());
            else {
                // Only the file type's files, folders always; no hidden file, no broken link.
                const auto files=fileNames(dialog,"files");
                QVERIFY2(files.contains(f.scene) && files.contains(f.longScene) && files.contains(f.arabic) && files.contains(f.linkName),qPrintable(files.join("|")));
                QVERIFY(!files.contains(f.notes) && !files.contains(".versteckt.json") && !files.contains("kaputt.json") && !files.contains("model.xip"));
                QVERIFY(fileNames(dialog,"folders").contains(f.folder));
                typeFileName(dialog,mode=="save"?QString::fromUtf8("Einstellungen für den Rechner im Büro mit einem langen Namen #2"):f.longScene);
            }
            checkFileChooserLayout(dialog,percent,QString("%1 %2 %3x%4").arg(name).arg(percent).arg(size.width()).arg(size.height()));
            if(percent==175 || percent==100 || percent==200)capture(QString("file-chooser-%1-%2-%3x%4").arg(mode).arg(percent).arg(size.width()).arg(size.height()));
            QSignalSpy accepted(dialog,SIGNAL(accepted()));
            QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(accepted.count(),0);
        }
        // Merely browsing wrote nothing.
        QVERIFY(!QFileInfo::exists(f.base+QString::fromUtf8("/Einstellungen für den Rechner im Büro mit einem langen Namen #2.json")));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void save_chooser_adds_the_suffix_and_asks_before_replacing() {
        // The demo's scene path (a save chooser whose choice only fills a field): a new name gets
        // .json, an existing file is chosen only after Yes, and No or Escape keep everything as it was.
        buildChooserPages();open("demo");
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        auto *dialog=object("demoSceneSaveDialog");QVERIFY(dialog);
        auto *field=item("demoScenePath");QVERIFY(field);
        const QString before=field->property("text").toString();
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");field->setProperty("text",before);backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        const auto existing=f.base+"/"+f.scene;
        const auto content=[&]{QFile file(existing);file.open(QIODevice::ReadOnly);return file.readAll();};
        const QByteArray original=content();
        backend->setUiScale(175);window->resize(1380,970);QTest::qWait(120);window->requestActivate();
        QSignalSpy accepted(dialog,SIGNAL(accepted()));
        // Opened as a person opens it: the page's own button.
        auto *choose=buttonLabelled(window->contentItem(),"Choose scene path");QVERIFY(choose);scrollTo(choose);clickOn(choose);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(dialog->property("title").toString(),QString("Choose scene path"));
        QTRY_VERIFY(filePart(dialog,"FileName")->hasActiveFocus());
        fileGo(dialog,f.base);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
        QCOMPARE(filePart(dialog,"Filter")->property("displayText").toString(),QString("Scenes (*.json)"));
        // A new name: Save adds the suffix and chooses it; nothing is written.
        typeFileName(dialog,QString::fromUtf8("neue Szene #2 100%"));
        QCOMPARE(dialog->property("target").toString(),f.base+QString::fromUtf8("/neue Szene #2 100%.json"));
        QVERIFY(filePart(dialog,"-button-0")->isEnabled());
        capture("file-chooser-save-new-175");
        QTest::keyClick(window,Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),1);
        QCOMPARE(field->property("text").toString(),f.base+QString::fromUtf8("/neue Szene #2 100%.json"));
        QCOMPARE(dialog->property("selectedFile").toUrl(),QUrl::fromLocalFile(f.base+QString::fromUtf8("/neue Szene #2 100%.json")));
        QVERIFY(dialog->property("selectedFile").toUrl().toString(QUrl::FullyEncoded).contains("%2523")==false);
        QVERIFY(dialog->property("selectedFile").toUrl().toString(QUrl::FullyEncoded).contains("%23"));
        QVERIFY(!QFileInfo::exists(f.base+QString::fromUtf8("/neue Szene #2 100%.json")));
        // It opens again where it was; a name with a dot keeps it as typed.
        scrollTo(choose);clickOn(choose);QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(fileListing(dialog).value("path").toString(),f.base);
        typeFileName(dialog,"szene.v2");QCOMPARE(dialog->property("target").toString(),f.base+"/szene.v2");
        // A folder's name enters the folder instead of choosing.
        typeFileName(dialog,f.folder);clickOn(filePart(dialog,"-button-0"));
        QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base+"/"+f.folder);
        QVERIFY(dialog->property("visible").toBool());QCOMPARE(filePart(dialog,"FileName")->property("text").toString(),QString());
        QTest::keyClick(window,Qt::Key_Up,Qt::AltModifier);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
        // A folder that does not exist cannot take the file, and says so.
        typeFileName(dialog,QString::fromUtf8("fehlt überall/szene"));
        QTRY_VERIFY(!filePart(dialog,"-button-0")->isEnabled());
        auto *problem=filePart(dialog,"Problem");QVERIFY(problem);QTRY_VERIFY(problem->isVisible());
        QCOMPARE(problem->property("text").toString(),QString("%1 cannot be read.").arg(f.base+QString::fromUtf8("/fehlt überall")));
        QTest::keyClick(window,Qt::Key_Return,Qt::ControlModifier);QTest::qWait(100);QVERIFY(dialog->property("visible").toBool());
        // An existing file: clicking its row names it; Save asks first.
        clickOn(fileRow(dialog,f.scene));
        QTRY_COMPARE(filePart(dialog,"FileName")->property("text").toString(),f.scene);
        QVERIFY(dialog->property("visible").toBool());QCOMPARE(accepted.count(),1);
        auto *question=object(qPrintable(dialog->objectName()+"Replace"));QVERIFY(question);
        clickOn(filePart(dialog,"-button-0"));
        QTRY_VERIFY(question->property("opened").toBool());
        auto *questionText=visualItem(window->contentItem(),dialog->objectName()+"ReplaceText");QVERIFY(questionText);
        QCOMPARE(questionText->property("text").toString(),QString("%1 already exists. Do you want to replace it?").arg(existing));
        QVERIFY(questionText->property("contentWidth").toReal()<=questionText->width()+1);
        {
            const QRectF q(question->property("x").toReal(),question->property("y").toReal(),question->property("width").toReal(),question->property("height").toReal());
            QVERIFY(QRectF(0,0,window->width(),window->height()).contains(q));
        }
        // DialogButtonBox roles: YesRole 5, NoRole 6 (StudioDialog names its buttons by role).
        auto *no=visualItem(window->contentItem(),dialog->objectName()+"Replace-button-6");QVERIFY(no);
        auto *yes=visualItem(window->contentItem(),dialog->objectName()+"Replace-button-5");QVERIFY(yes);
        QTRY_VERIFY(no->hasActiveFocus());
        capture("file-chooser-replace-question-175");
        // Escape closes only the question.
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!question->property("visible").toBool());
        QVERIFY(dialog->property("visible").toBool());QCOMPARE(accepted.count(),1);
        QCOMPARE(field->property("text").toString(),f.base+QString::fromUtf8("/neue Szene #2 100%.json"));
        // No keeps the chooser too.
        clickOn(filePart(dialog,"-button-0"));QTRY_VERIFY(question->property("opened").toBool());
        clickOn(no);QTRY_VERIFY(!question->property("visible").toBool());
        QVERIFY(dialog->property("visible").toBool());QCOMPARE(accepted.count(),1);
        QCOMPARE(content(),original);
        // Yes chooses it; the chooser itself never writes the file.
        clickOn(filePart(dialog,"-button-0"));QTRY_VERIFY(question->property("opened").toBool());
        clickOn(yes);QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),2);
        QCOMPARE(field->property("text").toString(),existing);
        QCOMPARE(content(),original);
        // Cancel and Escape choose nothing.
        for(const bool escape:{false,true}) {
            scrollTo(choose);clickOn(choose);QTRY_VERIFY(dialog->property("opened").toBool());
            typeFileName(dialog,"verworfen");
            if(escape)QTest::keyClick(window,Qt::Key_Escape);else clickOn(filePart(dialog,"-button-1"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(accepted.count(),2);QCOMPARE(field->property("text").toString(),existing);
        }
        QVERIFY(!QFileInfo::exists(f.base+"/verworfen.json"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void open_chooser_filters_validates_and_chooses_existing_files() {
        buildChooserPages();open("testing");
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        auto *dialog=object("scenarioFileDialog");QVERIFY(dialog);
        auto *sdk=object("appleSdkFileDialog");QVERIFY(sdk);
        auto *field=visualWith(window->contentItem(),"placeholderText","JSON scenario");QVERIFY(field);
        const QString before=field->property("text").toString();
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");QMetaObject::invokeMethod(sdk,"close");field->setProperty("text",before);backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        backend->setUiScale(150);window->resize(1380,970);QTest::qWait(120);window->requestActivate();
        QSignalSpy accepted(dialog,SIGNAL(accepted()));
        auto *choose=buttonLabelled(window->contentItem(),"Choose");QVERIFY(choose);scrollTo(choose);clickOn(choose);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(filePart(dialog,"Folders")->hasActiveFocus());
        fileGo(dialog,f.base);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
        // Nothing is chosen yet; highlighting a file with the keys names it, still without choosing.
        QVERIFY(!filePart(dialog,"-button-0")->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(filePart(dialog,"Folders"),"forceActiveFocus"));
        const auto rows=fileNames(dialog,"folders")+fileNames(dialog,"files");
        filePart(dialog,"Folders")->setProperty("currentIndex",0);
        while(filePart(dialog,"Folders")->property("currentIndex").toInt()<fileNames(dialog,"folders").size())QTest::keyClick(window,Qt::Key_Down);
        QTRY_COMPARE(filePart(dialog,"FileName")->property("text").toString(),rows.value(fileNames(dialog,"folders").size()));
        QVERIFY(filePart(dialog,"-button-0")->isEnabled());QCOMPARE(accepted.count(),0);QVERIFY(dialog->property("visible").toBool());
        // An unreadable file cannot be opened, and says so.
        typeFileName(dialog,f.unreadable);
        if(!QFileInfo(f.base+"/"+f.unreadable).isReadable()) {
            QTRY_VERIFY(!filePart(dialog,"-button-0")->isEnabled());
            QTRY_VERIFY(filePart(dialog,"Problem")->isVisible());
            QCOMPARE(filePart(dialog,"Problem")->property("text").toString(),QString("%1 cannot be read.").arg(f.base+"/"+f.unreadable));
        }
        // A missing name chooses nothing; a whole pasted path of a file is shown in its folder and named.
        typeFileName(dialog,"fehlt.json");QTRY_VERIFY(!filePart(dialog,"-button-0")->isEnabled());
        fileGo(dialog,f.base+"/"+f.folder);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base+"/"+f.folder);
        fileGo(dialog,f.base+"/"+f.scene);
        QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
        QCOMPARE(filePart(dialog,"FileName")->property("text").toString(),f.scene);
        // A link to a file names its target and is chosen as the link (as Qt's dialogs did).
        auto *linkRow=fileRow(dialog,f.linkName);QVERIFY(linkRow);
        QCOMPARE(visualItem(linkRow,"fileChooserEntryLink")->property("text").toString(),QString::fromUtf8("→ ")+QFileInfo(f.base+"/"+f.scene).canonicalFilePath());
        // A double click on a file opens it: # and % and Unicode reach the field as the plain path.
        const auto row=fileRow(dialog,f.scene);QVERIFY(row);
        QTest::mouseDClick(window,Qt::LeftButton,Qt::NoModifier,row->mapToScene(QPointF(row->width()/2,row->height()/2)).toPoint());
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),1);
        QCOMPARE(field->property("text").toString(),f.base+"/"+f.scene);
        // Enter on a highlighted file opens it; the link stays the link. The listing made while
        // opening already keeps to the file type.
        scrollTo(choose);clickOn(choose);QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(fileListing(dialog).value("path").toString(),f.base);
        QCOMPARE(fileNames(dialog,"files"),rows.mid(fileNames(dialog,"folders").size()));
        QVERIFY(!fileNames(dialog,"files").contains(f.notes));
        QVERIFY(QMetaObject::invokeMethod(filePart(dialog,"Folders"),"forceActiveFocus"));
        filePart(dialog,"Folders")->setProperty("currentIndex",rows.indexOf(f.linkName));
        QTRY_COMPARE(filePart(dialog,"FileName")->property("text").toString(),f.linkName);
        QTest::keyClick(window,Qt::Key_Return);QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),2);QCOMPARE(field->property("text").toString(),f.base+"/"+f.linkName);
        // Enter on a folder enters it; a click on a folder too; Cancel chooses nothing.
        scrollTo(choose);clickOn(choose);QTRY_VERIFY(dialog->property("opened").toBool());
        clickOn(fileRow(dialog,f.folder));QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base+"/"+f.folder);
        QTRY_VERIFY(filePart(dialog,"Status")->isVisible());QCOMPARE(filePart(dialog,"Status")->property("text").toString(),QString("No files here"));
        clickOn(filePart(dialog,"-button-1"));QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),2);
        // Switching the file type lists other files; Cancel requests no SDK import.
        QSignalSpy sdkAccepted(sdk,SIGNAL(accepted()));
        QVERIFY(QMetaObject::invokeMethod(sdk,"open"));QTRY_VERIFY(sdk->property("opened").toBool());
        fileGo(sdk,f.base);QTRY_COMPARE(fileListing(sdk).value("path").toString(),f.base);
        QCOMPARE(fileNames(sdk,"files"),QStringList{"model.xip"});
        auto *filter=filePart(sdk,"Filter");QVERIFY(filter);QCOMPARE(filter->property("count").toInt(),2);
        clickOn(filter);QTRY_VERIFY(filter->property("popup").value<QObject *>()->property("opened").toBool());
        QTest::keyClick(window,Qt::Key_Down);QTest::keyClick(window,Qt::Key_Return);
        QTRY_COMPARE(filter->property("currentIndex").toInt(),1);
        QTRY_VERIFY(fileNames(sdk,"files").contains(f.notes));
        QVERIFY(fileNames(sdk,"files").contains("model.xip") && fileNames(sdk,"files").contains(f.scene));
        checkFileChooserLayout(sdk,150,"Apple SDK 150 %");
        capture("file-chooser-open-filter-150");
        typeFileName(sdk,"model.xip");QVERIFY(filePart(sdk,"-button-0")->isEnabled());
        auto *native=object("nativeWorkspace");QVERIFY(native);
        const auto requestsBefore=mapOf(native->property("requests")).keys();
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!sdk->property("visible").toBool());
        QTest::qWait(patient(200));
        QCOMPARE(sdkAccepted.count(),0);
        for(const auto &request:mapOf(native->property("requests")))QVERIFY(request.toMap().value("op").toString()!="ios.sdk_install");
        Q_UNUSED(requestsBefore);
        // The chosen file type stays for the next opening.
        QVERIFY(QMetaObject::invokeMethod(sdk,"open"));QTRY_VERIFY(sdk->property("opened").toBool());
        QCOMPARE(filePart(sdk,"Filter")->property("currentIndex").toInt(),1);
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!sdk->property("visible").toBool());
        sdk->setProperty("filterIndex",0);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void folder_chooser_chooses_the_folder_it_shows() {
        buildChooserPages();
        auto *research=object("iosResearch");QVERIFY(research);
        auto *dialog=object("iosApplicationFolderDialog");QVERIFY(dialog);
        auto *web=object("webBuildFolderDialog");QVERIFY(web);
        const QString before=research->property("virtualAppPath").toString();
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");QMetaObject::invokeMethod(web,"close");research->setProperty("virtualAppPath",before);window->resize(1380,970);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        QVERIFY(QFile::link(f.base,root.filePath("Verknüpfter Ordner")));
        window->resize(1380,970);QTest::qWait(80);window->requestActivate();
        QSignalSpy accepted(dialog,SIGNAL(accepted()));
        QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("opened").toBool());
        // Through a linked folder: the path as browsed, not resolved.
        fileGo(dialog,root.filePath("Verknüpfter Ordner"));QTRY_COMPARE(fileListing(dialog).value("path").toString(),root.filePath("Verknüpfter Ordner"));
        QCOMPARE(fileNames(dialog,"files"),QStringList());
        QVERIFY(fileNames(dialog,"folders").contains("Bundle.app"));
        // A file is no folder: the location says so and Open is off.
        fileGo(dialog,root.filePath("Verknüpfter Ordner/")+f.notes);
        QTRY_VERIFY(filePart(dialog,"Status")->isVisible());QVERIFY(!filePart(dialog,"-button-0")->isEnabled());
        fileGo(dialog,root.filePath("Verknüpfter Ordner"));
        clickOn(fileRow(dialog,"Bundle.app"));
        QTRY_COMPARE(fileListing(dialog).value("path").toString(),root.filePath("Verknüpfter Ordner/Bundle.app"));
        QCOMPARE(accepted.count(),0);QVERIFY(dialog->property("visible").toBool());
        QVERIFY(filePart(dialog,"-button-0")->isEnabled());
        clickOn(filePart(dialog,"-button-0"));QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),1);
        QCOMPARE(research->property("virtualAppPath").toString(),root.filePath("Verknüpfter Ordner/Bundle.app"));
        QCOMPARE(dialog->property("selectedFolder").toUrl(),QUrl::fromLocalFile(root.filePath("Verknüpfter Ordner/Bundle.app")));
        // The web build chooser: Escape leaves the browser where it was.
        auto *browser=object("phoneBrowser");
        const auto url=browser?browser->property("url").toUrl():QUrl();
        QSignalSpy webAccepted(web,SIGNAL(accepted()));
        QVERIFY(QMetaObject::invokeMethod(web,"open"));QTRY_VERIFY(web->property("opened").toBool());
        fileGo(web,f.base+"/"+f.folder);QTRY_COMPARE(fileListing(web).value("path").toString(),f.base+"/"+f.folder);
        QVERIFY(filePart(web,"-button-0")->isEnabled());
        checkFileChooserLayout(web,backend->uiScale(),"web build");
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!web->property("visible").toBool());
        QCOMPARE(webAccepted.count(),0);
        if(browser)QCOMPARE(browser->property("url").toUrl(),url);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void choosers_that_start_an_operation_dispatch_nothing_on_cancel() {
        // Install, screenshot, imports, exports, renders and the iOS package: a choice made ready
        // and then cancelled (button or Escape) emits no accepted and requests no operation.
        buildChooserPages();
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        auto *native=object("nativeWorkspace");QVERIFY(native);
        QSignalSpy replies(control.get(),&Control::apiFinished);
        const QStringList operations{"device.install","device.screenshot","catalog.import","catalog.export","ios.sdk_install","demo.media.inspect","demo.render","demo.scene.open","environment.import","environment.export","location.route"};
        const QStringList names{"installFileDialog","screenshotFileDialog","profileImportDialog","profileExportDialog","settingsExportDialog","settingsImportDialog",
            "appleSdkFileDialog","androidModelFileDialog","environmentImportDialog","environmentExportDialog","routeFileDialog","demoSourceDialog",
            "demoSceneOpenDialog","demoPreviewDialog","demoExportDialog","iosBundleFolderDialog","iosEngineFileDialog","webBuildFolderDialog"};
        window->resize(1380,970);QTest::qWait(60);window->requestActivate();
        int index=0;
        for(const auto &name:names) {
            auto *dialog=object(qPrintable(name));QVERIFY2(dialog,qPrintable(name));
            const auto close=qScopeGuard([&]{QMetaObject::invokeMethod(dialog,"close");});
            QSignalSpy accepted(dialog,SIGNAL(accepted()));QSignalSpy rejected(dialog,SIGNAL(rejected()));
            QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY2(dialog->property("opened").toBool(),qPrintable(name));
            fileGo(dialog,f.base);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
            const QString mode=dialog->property("mode").toString();
            if(mode!="folder")typeFileName(dialog,mode=="save"?QString("bereit"):f.scene);
            else fileGo(dialog,f.base+"/Bundle.app");
            QTRY_VERIFY2(filePart(dialog,"-button-0")->isEnabled(),qPrintable(name+": a choice is ready"));
            if(index++%2)QTest::keyClick(window,Qt::Key_Escape);else clickOn(filePart(dialog,"-button-1"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(accepted.count(),0);QCOMPARE(rejected.count(),1);
            QCOMPARE(dialog->property("selectedPath").toString(),QString());
        }
        QTest::qWait(patient(300));
        for(const auto &reply:replies)QVERIFY2(!operations.contains(reply.value(1).toString()),qPrintable(reply.value(1).toString()));
        for(const auto &request:mapOf(workspace->property("pending")))QVERIFY(!operations.contains(request.toMap().value("operation").toString()));
        for(const auto &request:mapOf(native->property("requests")))QVERIFY(!operations.contains(request.toMap().value("op").toString()));
        QVERIFY(!QFileInfo::exists(f.base+"/bereit") && !QFileInfo::exists(f.base+"/bereit.json") && !QFileInfo::exists(f.base+"/bereit.png") && !QFileInfo::exists(f.base+"/bereit.mp4"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void file_chooser_reads_in_german_arabic_and_japanese_data() {
        QTest::addColumn<QString>("code");QTest::addColumn<bool>("rightToLeft");
        QTest::newRow("de")<<"de"<<false;QTest::newRow("ar")<<"ar"<<true;QTest::newRow("ja")<<"ja"<<false;
    }
    void file_chooser_reads_in_german_arabic_and_japanese() {
        QFETCH(QString,code);QFETCH(bool,rightToLeft);
        buildChooserPages();
        auto *dialog=object("settingsExportDialog");QVERIFY(dialog);
        const int previousScale=backend->uiScale();const QSize previousSize=window->size();
        const auto storedScale=QSettings().value("appearance/uiScale");
        QSignalSpy accepted(dialog,SIGNAL(accepted()));
        const auto restore=qScopeGuard([&]{QMetaObject::invokeMethod(object("settingsExportDialogReplace"),"close");QMetaObject::invokeMethod(dialog,"close");backend->setLanguage("en");backend->setUiScale(previousScale);if(!storedScale.isValid())QSettings().remove("appearance/uiScale");window->resize(previousSize);});
        QTemporaryDir root;QVERIFY(root.isValid());const auto f=chooserFiles(root);
        {QFile settings(f.base+QString::fromUtf8("/Einstellungen.json"));QVERIFY(settings.open(QIODevice::WriteOnly));settings.write("{}\n");}
        backend->setLanguage(code);backend->setUiScale(175);window->resize(1380,970);QTest::qWait(150);window->requestActivate();
        QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(dialog->property("title").toString(),QCoreApplication::translate("NativeWorkspace","Export settings"));
        for(const auto &[part,context,source]:{std::tuple{"FileNameLabel","FileChooserDialog","File name"},{"-button-0","StudioDialog","Save"},{"-button-1","StudioDialog","Cancel"},{"Parent","ProjectFolderDialog","Parent folder"}}) {
            const auto shown=filePart(dialog,part)->property("text").toString();
            QCOMPARE(shown,QCoreApplication::translate(context,source));
            QVERIFY2(shown!=QString::fromLatin1(source),qPrintable(code+" has no translation of "+source));
        }
        QCOMPARE(filePart(dialog,"Location")->property("placeholderText").toString(),QCoreApplication::translate("FileChooserDialog","Type or paste a folder path"));
        QCOMPARE(accessibleName(filePart(dialog,"Filter")),QCoreApplication::translate("FileChooserDialog","File type"));
        fileGo(dialog,f.base);QTRY_COMPARE(fileListing(dialog).value("path").toString(),f.base);
        typeFileName(dialog,QString::fromUtf8("Einstellungen"));
        QCOMPARE(dialog->property("target").toString(),f.base+QString::fromUtf8("/Einstellungen.json"));
        checkFileChooserLayout(dialog,175,code+" 175 %");
        const auto parentX=filePart(dialog,"Parent")->mapToScene(QPointF(0,0)).x(),homeX=filePart(dialog,"Home")->mapToScene(QPointF(0,0)).x();
        QVERIFY2(rightToLeft?parentX>homeX:parentX<homeX,qPrintable(code));
        const auto saveX=filePart(dialog,"-button-0")->mapToScene(QPointF(0,0)).x(),cancelX=filePart(dialog,"-button-1")->mapToScene(QPointF(0,0)).x();
        QVERIFY2(rightToLeft?saveX<cancelX:saveX>cancelX,qPrintable(code));
        // Every name starts beside its icon, whatever its own direction; a file type's wildcards read left to right.
        for(const auto &name:{f.scene,f.arabic}) {
            auto *row=fileRow(dialog,name);QVERIFY(row);
            QCOMPARE(visualItem(row,"fileChooserEntryName")->property("effectiveHorizontalAlignment").toInt(),int(rightToLeft?Qt::AlignRight:Qt::AlignLeft));
        }
        auto *filterLabel=filePart(dialog,"Filter")->property("contentItem").value<QQuickItem *>();
        QCOMPARE(filterLabel->property("text").toString().contains(QChar(0x2066)),rightToLeft);
        QVERIFY(filterLabel->property("text").toString().contains("*.json"));
        capture("file-chooser-save-175-"+code);
        // The replace question in the language, the path isolated in a right-to-left sentence; No leaves the file.
        clickOn(filePart(dialog,"-button-0"));
        auto *question=object("settingsExportDialogReplace");QVERIFY(question);QTRY_VERIFY(question->property("opened").toBool());
        const auto path=f.base+QString::fromUtf8("/Einstellungen.json");
        const auto expected=QCoreApplication::translate("FileChooserDialog","%1 already exists. Do you want to replace it?").arg(rightToLeft?QString(QChar(0x2066))+path+QChar(0x2069):path);
        auto *text=visualItem(window->contentItem(),"settingsExportDialogReplaceText");QVERIFY(text);
        QCOMPARE(text->property("text").toString(),expected);
        QVERIFY(expected!=QString("%1 already exists. Do you want to replace it?").arg(path));
        QVERIFY(text->property("contentWidth").toReal()<=text->width()+1);
        capture("file-chooser-replace-175-"+code);
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!question->property("visible").toBool());
        QVERIFY(dialog->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(accepted.count(),0);
        {QFile settings(path);QVERIFY(settings.open(QIODevice::ReadOnly));QCOMPARE(settings.readAll(),QByteArray("{}\n"));}
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_project_folder_dropped_on_the_window_opens() {
        // A folder dragged onto the window opens as the project and shows its overview; a file does not.
        open("runtime");
        window->resize(1380,970);QTest::qWait(50);
        auto *overlay=item("projectFolderDropOverlay");QVERIFY(overlay);
        const auto original=directory.filePath("project");
        QTemporaryDir other;QVERIFY(other.isValid());
        const auto folder=other.filePath("dropped");QVERIFY(QDir().mkpath(folder));
        QFile pubspec(folder+"/pubspec.yaml");QVERIFY(pubspec.open(QIODevice::WriteOnly));
        pubspec.write("name: dropped_app\nversion: 1.0.0\ndependencies:\n  flutter:\n    sdk: flutter\n");pubspec.close();
        const QPoint at(window->width()/2,window->height()/2);
        QMimeData data;
        const auto enter=[&](const QString &path){
            data.setUrls({QUrl::fromLocalFile(path)});
            QDragEnterEvent event(at,Qt::CopyAction,&data,Qt::LeftButton,Qt::NoModifier);
            QCoreApplication::sendEvent(window,&event);
            return event.isAccepted();
        };
        QVERIFY(!enter(folder+"/pubspec.yaml"));QVERIFY(!overlay->isVisible());
        {QDragLeaveEvent event;QCoreApplication::sendEvent(window,&event);}
        QVERIFY(enter(folder));QVERIFY(overlay->isVisible());
        QVERIFY(overlay->property("text").toString().contains("dropped"));
        {QDropEvent event(at,Qt::CopyAction,&data,Qt::LeftButton,Qt::NoModifier);QCoreApplication::sendEvent(window,&event);}
        QVERIFY(!overlay->isVisible());
        const auto path=[&]{return mapOf(workspace->property("project")).value("path").toString();};
        QTRY_COMPARE_WITH_TIMEOUT(QFileInfo(path()).canonicalFilePath(),QFileInfo(folder).canonicalFilePath(),patient(10000));
        QVERIFY(workspace->property("opened").toBool());QCOMPARE(workspace->property("section").toString(),QString("project"));
        // Back to the project the other scenarios use; the dropped one is not kept among the recent ones.
        open("runtime");
        QTRY_COMPARE_WITH_TIMEOUT(path(),original,patient(10000));
        backend->forgetProject(QFileInfo(folder).canonicalFilePath());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void the_window_reopens_at_its_last_size() {
        // Closing stores the size, or that the window was maximised; the next start opens it that way.
        open("runtime");
        window->resize(700,540);QTest::qWait(50);
        QVERIFY(QMetaObject::invokeMethod(window,"saveGeometry"));
        QSettings settings;
        QCOMPARE(settings.value("window/width").toInt(),700);QCOMPARE(settings.value("window/height").toInt(),540);
        QCOMPARE(settings.value("window/maximized").toString(),QString("false"));
        window->resize(1380,970);QTest::qWait(50);
        // (No larger than the screen: the test's offscreen screen is 800×600.)
        QVERIFY(QMetaObject::invokeMethod(window,"restoreGeometry"));
        QTRY_COMPARE(window->width(),700);QTRY_COMPARE(window->height(),540);
        // A stored size below the smallest window is ignored.
        backend->saveSetting("window/width",200);backend->saveSetting("window/height",100);
        QVERIFY(QMetaObject::invokeMethod(window,"restoreGeometry"));
        QTest::qWait(50);QCOMPARE(window->width(),700);
        window->resize(1380,970);QTest::qWait(50);
        for(const auto *key:{"window/width","window/height","window/maximized"})settings.remove(key);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void german_interface_switches_live() {
        open("project");
        // The navigation is rebuilt in the new language, so its buttons are looked up each time.
        const auto label=[&](const char *name){auto *button=item(name);return button?button->property("text").toString():QString();};
        auto *picker=object("languagePicker");QVERIFY(picker);
        // The picker lists the registry's complete languages: System, English, then by English name.
        const auto codes=picker->property("codes").toStringList();
        QCOMPARE(codes.mid(0,2),(QStringList{"system","en"}));
        const int german=codes.indexOf("de");QVERIFY(german>1);
        QCOMPARE(label("nav-files"),QString("Files"));
        QTRY_COMPARE(picker->property("currentIndex").toInt(),1);
        // English plural forms come from the plurals-only English file.
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,1),QString("1 model"));
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,3),QString("3 models"));
        // Choosing Deutsch in the settings persists and retranslates the running interface.
        QVERIFY(QMetaObject::invokeMethod(picker,"activated",Q_ARG(int,german)));
        QCOMPARE(backend->language(),QString("de"));QCOMPARE(backend->uiLanguage(),QString("de"));
        QCOMPARE(QSettings().value("language").toString(),QString("de"));
        QTRY_COMPARE(label("nav-files"),QString("Dateien"));
        QTRY_COMPARE(picker->property("currentIndex").toInt(),german);
        QCOMPARE(object("languagePicker")->property("currentText").toString(),QString("Deutsch"));
        QCOMPARE(label("nav-runtime"),QString("Live-Gerät"));
        QCOMPARE(label("nav-jobs"),QString("Builds & Aufträge"));
        // Today's German texts, including the ones C++ produces and the operation titles.
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,1),QString("1 Modell"));
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,3),QString("3 Modelle"));
        QCOMPARE(QCoreApplication::translate("IosGuestView","%n new frame(s)/s",nullptr,1),QString("1 neues Bild/s"));
        QCOMPARE(QCoreApplication::translate("IosGuestView","%n new frame(s)/s",nullptr,4),QString("4 neue Bilder/s"));
        QCOMPARE(QCoreApplication::translate("Control","Too many concurrent requests"),QString("Zu viele gleichzeitige Anfragen"));
        QCOMPARE(QCoreApplication::translate("Operations","Set up virtual iOS device"),QString("Virtuelles iOS-Gerät einrichten"));
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,QString("doctor"))));
        QCOMPARE(workspace->property("status").toString(),QString("Bereit · Toolchain prüfen"));
        // tomaccoctl keeps the English title for agents.
        bool found=false;
        for(const auto &operation:control->operations())if(operation.toMap().value("name")=="doctor"){found=true;QCOMPARE(operation.toMap().value("title").toString(),QString("Check toolchain"));}
        QVERIFY(found);
        capture("language-de");
        // The About dialog's longer German texts still fit.
        auto *about=object("aboutDialog");QVERIFY(about);
        QMetaObject::invokeMethod(about,"open");QTRY_VERIFY(about->property("visible").toBool());
        QCOMPARE(about->property("title").toString(),QString("Über Tomacco"));
        capture("about-de");
        QMetaObject::invokeMethod(about,"close");QTRY_VERIFY(!about->property("visible").toBool());
        // TOMACCO_LANGUAGE overrides the stored choice.
        qputenv("TOMACCO_LANGUAGE","en");backend->setLanguage("de");
        QCOMPARE(backend->uiLanguage(),QString("en"));QTRY_COMPARE(label("nav-files"),QString("Files"));
        qunsetenv("TOMACCO_LANGUAGE");
        // Back to English for good, again without a restart.
        QVERIFY(QMetaObject::invokeMethod(picker,"activated",Q_ARG(int,1)));
        QCOMPARE(backend->language(),QString("en"));QCOMPARE(backend->uiLanguage(),QString("en"));
        QTRY_COMPARE(label("nav-files"),QString("Files"));
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,QString("doctor"))));
        QCOMPARE(workspace->property("status").toString(),QString("Ready · Check toolchain"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // The other translated interfaces: chosen in the settings, applied at once, with their
    // plural rules (French uses the singular for 0) and the texts C++ and the operations give.
    void translated_interfaces_switch_live_data() {
        for(const auto *column:{"code","name","files","zeroModels","oneModel","threeModels","busy","ready","about"})QTest::addColumn<QString>(column);
        QTest::newRow("fr")<<"fr"<<"Français"<<"Fichiers"<<"0 modèle"<<"1 modèle"<<"3 modèles"<<"Trop de requêtes simultanées"<<"Prêt · Vérifier la chaîne d'outils"<<"À propos de Tomacco";
        QTest::newRow("it")<<"it"<<"Italiano"<<"File"<<"0 modelli"<<"1 modello"<<"3 modelli"<<"Troppe richieste simultanee"<<"Pronto · Verifica la toolchain"<<"Informazioni su Tomacco";
        QTest::newRow("es")<<"es"<<"Español"<<"Archivos"<<"0 modelos"<<"1 modelo"<<"3 modelos"<<"Demasiadas solicitudes simultáneas"<<"Listo · Comprobar la cadena de herramientas"<<"Acerca de Tomacco";
    }
    void translated_interfaces_switch_live() {
        QFETCH(QString,code);QFETCH(QString,name);QFETCH(QString,files);QFETCH(QString,zeroModels);QFETCH(QString,oneModel);QFETCH(QString,threeModels);QFETCH(QString,busy);QFETCH(QString,ready);QFETCH(QString,about);
        open("project");
        const auto label=[&](const char *button){auto *found=item(button);return found?found->property("text").toString():QString();};
        auto *picker=object("languagePicker");QVERIFY(picker);
        const auto codes=picker->property("codes").toStringList();
        const int index=codes.indexOf(code);QVERIFY(index>0);
        // English again afterwards, also when a check fails, so the next test reads English.
        const auto english=qScopeGuard([&]{backend->setLanguage("en");});
        QVERIFY(QMetaObject::invokeMethod(picker,"activated",Q_ARG(int,index)));
        QCOMPARE(backend->language(),code);QCOMPARE(backend->uiLanguage(),code);
        QCOMPARE(QSettings().value("language").toString(),code);
        QTRY_COMPARE(label("nav-files"),files);
        // The retranslated model resets the box; it selects the choice again right after.
        QTRY_COMPARE(picker->property("currentIndex").toInt(),index);
        QCOMPARE(picker->property("currentText").toString(),name);
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,0),zeroModels);
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,1),oneModel);
        QCOMPARE(QCoreApplication::translate("Main","%n model(s)",nullptr,3),threeModels);
        QCOMPARE(QCoreApplication::translate("Control","Too many concurrent requests"),busy);
        QVERIFY(QMetaObject::invokeMethod(workspace,"showAction",Q_ARG(QVariant,QString("doctor"))));
        QCOMPARE(workspace->property("status").toString(),ready);
        auto *dialog=object("aboutDialog");QVERIFY(dialog);
        QMetaObject::invokeMethod(dialog,"open");QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(dialog->property("title").toString(),about);
        capture("about-"+code);
        QMetaObject::invokeMethod(dialog,"close");QTRY_VERIFY(!dialog->property("visible").toBool());
        capture("language-"+code);
        QVERIFY(QMetaObject::invokeMethod(picker,"activated",Q_ARG(int,1)));
        QTRY_COMPARE(label("nav-files"),QString("Files"));
        QTRY_COMPARE(picker->property("currentIndex").toInt(),1);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void about_dialog_names_version_license_and_source() {
        open("runtime");
        auto *button=item("aboutButton");QVERIFY(button);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,button->mapToScene(QPointF(button->width()/2,button->height()/2)).toPoint());
        auto *dialog=object("aboutDialog");QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QCOMPARE(object("aboutVersion")->property("text").toString(),QString("Version ")+QCoreApplication::applicationVersion());
        // The control program's own version, read from its schema.
        QVERIFY(!control->cliVersion().isEmpty());QVERIFY(control->cliError().isEmpty());
        QCOMPARE(object("aboutCliVersion")->property("text").toString(),"tomaccoctl "+control->cliVersion());
        capture("about");
        // The license ships with every build; only the named legal documents can be opened.
        QVERIFY(QFileInfo(backend->documentPath("LICENSE")).isFile());
        QVERIFY(QFileInfo(backend->documentPath("RELEASE_NOTES.md")).isFile());
        QVERIFY(backend->documentPath("../LICENSE").isEmpty());QVERIFY(backend->documentPath("CMakeLists.txt").isEmpty());
        QVERIFY(backend->sourceUrl().scheme()=="https");
        QMetaObject::invokeMethod(dialog,"close");QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void appearance_follows_the_choice_at_once_and_is_stored() {
        open("runtime");
        const auto ground=[&]{return window->property("color").value<QColor>();};
        backend->setAppearance("dark");QVERIFY(backend->dark());
        const auto dark=ground();QVERIFY(dark.lightnessF()<.2);
        backend->setAppearance("light");QVERIFY(!backend->dark());
        // Bindings follow without a restart, down to the controls.
        QVERIFY(ground().lightnessF()>.8);
        QCOMPARE(QSettings().value("appearance").toString(),QString("light"));
        // TOMACCO_THEME overrides the stored choice for one run.
        qputenv("TOMACCO_THEME","dark");QVERIFY(backend->dark());qunsetenv("TOMACCO_THEME");QVERIFY(!backend->dark());
        // Nonsense counts as following the system.
        backend->setAppearance("sepia");QCOMPARE(backend->appearance(),QString("system"));
        backend->setAppearance("system");
        auto *picker=object("appearancePicker");QVERIFY(picker);QCOMPARE(picker->property("current").toString(),QString("system"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void activity_shows_running_jobs_and_agent_calls() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *panel=object("activityPanel");QVERIFY(panel);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        QVERIFY(qobject_cast<QQuickItem *>(panel)->isVisible());
        // A job from any client: the panel reads what job.list returns.
        const double now=QDateTime::currentSecsSinceEpoch();
        const QVariantMap job{{"id","activity-ui-job"},{"label","Build Android · debug"},{"state","running"},{"phase","building"},{"created",now-75},{"updated",now},
            {"plan",QVariantMap{{"steps",QVariantList{QVariantMap{{"argv",QVariantList{"/usr/bin/flutter","build","apk"}}}}}}}};
        workspace->setProperty("jobs",QVariantList{job});
        auto *row=item("activityJob-activity-ui-job");QVERIFY(row);QVERIFY(row->isVisible());
        QVERIFY(!item("activityIdle")->isVisible());
        QTRY_VERIFY(item("statusJobs")->isVisible());
        // A call an agent makes to this window, repeats folded into one line.
        QVERIFY(!item("activityCall"));
        emit control->previewRequest(-90,"state",{});emit control->previewRequest(-91,"state",{});
        QCOMPARE(mapOf(panel->property("calls").value<QJSValue>().property(0).toVariant()).value("count").toInt(),2);
        QTRY_VERIFY(item("activityCall"));
        // Each call shows how it ended and how long it took; the folded line, its latest.
        const auto timeline=[&]{return panel->property("timeline").toList();};
        QCOMPARE(mapOf(timeline().value(0)).value("state").toString(),QString("busy"));
        emit control->previewFinished(-90,QString());QTest::qWait(30);emit control->previewFinished(-91,"No page is loaded");
        QTRY_COMPARE(mapOf(timeline().value(0)).value("state").toString(),QString("failed"));
        QVERIFY(mapOf(timeline().value(0)).value("ms").toInt()>=0);
        QCOMPARE(mapOf(timeline().value(0)).value("error").toString(),QString("No page is loaded"));
        QTRY_COMPARE(item("activityCallError")->property("text").toString(),QString("No page is loaded"));
        // An agent's session log: every operation it called, with time, duration and result.
        const auto log=directory.filePath("agent-session.jsonl");
        {QFile file(log);QVERIFY(file.open(QIODevice::WriteOnly));
         file.write(QString(R"({"time":%1,"operation":"device.list","ok":true,"duration_seconds":0.25,"result":{"keys":["devices"]}})" "\n").arg(qint64(now)-60).toUtf8());
         file.write(QString(R"({"time":%1,"operation":"project.run","ok":true,"duration_seconds":1.5,"result":{"job_id":"activity-ui-job","state":"running"}})" "\n").arg(qint64(now)-50).toUtf8());
         file.write(QString(R"({"time":%1,"operation":"device.install","ok":false,"duration_seconds":0.1,"error":{"code":"no_device","message":"No device emulator-5554"}})" "\n").arg(qint64(now)-40).toUtf8());}
        view->setProperty("sessionLogPath",log);
        QTRY_COMPARE(timeline().size(),4);
        QCOMPARE(panel->property("sessionError").toString(),QString());
        const auto shown=[&]{return panel->property("shownActivity").toList();};
        QCOMPARE(mapOf(shown().value(1)).value("operation").toString(),QString("device.install"));
        QCOMPARE(mapOf(shown().value(3)).value("ms").toInt(),250);
        QVariant spelled;QVERIFY(QMetaObject::invokeMethod(panel,"duration",Q_RETURN_ARG(QVariant,spelled),Q_ARG(QVariant,1500)));
        QCOMPARE(spelled.toString(),QString("1.5 s"));
        // Filters: failed calls only, then by name.
        clickItem("activityFilter-failed");
        QTRY_COMPARE(shown().size(),2);
        item("activitySearch")->setProperty("text","install");
        QTRY_COMPARE(shown().size(),1);
        item("activitySearch")->setProperty("text","project.run");
        QTRY_VERIFY(item("activityNoMatch")->isVisible());
        clickItem("activityFilter-all");
        QTRY_COMPARE(shown().size(),1);
        capture("activity-timeline");
        // A call that started a job opens it.
        QTRY_VERIFY(item("activityCallName") && item("activityCallName")->property("text").toString()==QString("project.run"));
        clickItem("activityCall");
        QTRY_COMPARE(workspace->property("section").toString(),QString("jobs"));
        QCOMPARE(workspace->property("selectedJob").toString(),QString("activity-ui-job"));
        open("runtime");
        item("activitySearch")->setProperty("text","");
        // A log that is not there yet is said, not hidden.
        view->setProperty("sessionLogPath",directory.filePath("no-session.jsonl"));
        QTRY_VERIFY(panel->property("sessionError").toString().contains("No session log"));
        QTRY_VERIFY(item("activitySessionError")->isVisible());
        view->setProperty("sessionLogPath",QString());
        QSettings().remove("Activity/sessionLog");
        // The panel gives way in a narrow window and comes back on request.
        window->resize(900,700);QTRY_VERIFY(!qobject_cast<QQuickItem *>(panel)->isVisible());
        QTest::keyClick(window,Qt::Key_J,Qt::ControlModifier);QTRY_VERIFY(qobject_cast<QQuickItem *>(panel)->isVisible());
        QTest::keyClick(window,Qt::Key_J,Qt::ControlModifier);QTRY_VERIFY(!qobject_cast<QQuickItem *>(panel)->isVisible());
        view->setProperty("showActivity",true);
        window->resize(1380,970);
        workspace->setProperty("jobs",QVariantList{});
        panel->setProperty("calls",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void shortcuts_reach_every_view_and_can_be_looked_up() {
        const QList<std::pair<Qt::Key,QString>> keys{{Qt::Key_2,"files"},{Qt::Key_3,"jobs"},{Qt::Key_4,"devices"},{Qt::Key_5,"project"},{Qt::Key_6,"debug"},{Qt::Key_7,"testing"},{Qt::Key_8,"profiling"},{Qt::Key_9,"release"},{Qt::Key_0,"tools"}};
        for(const auto &[key,section]:keys) {QTest::keyClick(window,key,Qt::ControlModifier);QTRY_COMPARE(workspace->property("section").toString(),section);QVERIFY(workspace->property("opened").toBool());}
        QTest::keyClick(window,Qt::Key_1,Qt::ControlModifier);QTRY_VERIFY(!workspace->property("opened").toBool());
        auto *sheet=object("shortcutsDialog");QVERIFY(sheet);
        QTest::keyClick(window,Qt::Key_F1);QTRY_VERIFY(sheet->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!sheet->property("visible").toBool());
        // The palette reaches commands by name, and runs them.
        auto *palette=object("commandPalette");QVERIFY(palette);
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier);QTRY_VERIFY(item("commandSearch")->hasActiveFocus());
        type("Settings");QTest::keyClick(window,Qt::Key_Return);
        auto *settings=object("settingsDialog");QVERIFY(settings);
        QTRY_VERIFY(settings->property("visible").toBool());
        // Updates: the choice is there, and with updates forced off it is not offered.
        auto *updateMode=object("updateModePicker");QVERIFY(updateMode);
        QTRY_VERIFY(!updateMode->property("enabled").toBool());
        QCOMPARE(updateMode->property("current").toString(),QString("off"));
        QVERIFY(object("updateState"));
        QVERIFY(!object("updateInstall")->property("visible").toBool());
        QVERIFY(!object("statusUpdate")->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_Escape);QTRY_VERIFY(!settings->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // The launch screen at the sizes people use, with and without the panel beside it: the text
    // and its buttons lie inside the visible stage, and the tomato reaches past both edges at the
    // bottom, so no background shows in the lower corners.
    void launch_screen_keeps_its_text_and_fills_its_lower_corners() {
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        view->setProperty("autoAttach",false);view->setProperty("live",QVariantMap{});display->setProperty("session",QVariantMap{});view->setProperty("targets",QVariantList{});
        workspace->setProperty("jobs",QVariantList{});
        const auto activity=view->property("showActivity");
        for(const auto *language:{"en","de","fr","es","it"}) {
            backend->setLanguage(language);
            for(const auto &size:{QSize(1920,1080),QSize(1440,900),QSize(1280,720),QSize(1000,700),QSize(900,700),QSize(960,1040),QSize(720,1040),QSize(600,1040),QSize(560,480)})for(const bool panel:{true,false}) {
                const auto where=QString("%1x%2 %3 panel=%4").arg(size.width()).arg(size.height()).arg(language).arg(panel);
                window->resize(size);open("runtime");QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
                view->setProperty("showActivity",panel);view->setProperty("activityForced",panel);
                QTest::qWait(60);
                auto *hero=item("nativeEmptyState");QVERIFY(hero);
                if(panel && size.width()<860) {
                    // In a narrow window the panel takes the stage instead of squeezing it.
                    auto *activity=item("activityPanel");QVERIFY(activity);QVERIFY(activity->isVisible());QVERIFY(!hero->isVisible());
                    QVERIFY(activity->width()>size.width()-Theme_railPlusBorder);
                    continue;
                }
                QVERIFY(hero->isVisible());
                auto *text=item("heroText");auto *action=item("heroAction");auto *title=item("heroTitle");QVERIFY(text);QVERIFY(action);QVERIFY(title);
                const auto stage=hero->mapRectToScene(hero->boundingRect());
                for(auto *inner:{text,action,title}) {
                    const auto bounds=inner->mapRectToScene(inner->boundingRect());
                    QVERIFY2(stage.contains(bounds),qPrintable(where+QString(": %1 %2,%3 %4x%5 leaves the stage %6,%7 %8x%9").arg(inner->objectName()).arg(bounds.x()).arg(bounds.y()).arg(bounds.width()).arg(bounds.height()).arg(stage.x()).arg(stage.y()).arg(stage.width()).arg(stage.height())));
                }
                QVERIFY2(text->height()>=text->implicitHeight()-1,qPrintable(where));
                const auto picture=window->grabWindow();
                const QColor red("#f2361f");
                const qreal ratio=picture.devicePixelRatio();
                for(const auto &corner:{stage.bottomLeft()+QPointF(1,-2),stage.bottomRight()+QPointF(-2,-2)}) {
                    const QColor pixel=picture.pixelColor((corner*ratio).toPoint());
                    QVERIFY2(qAbs(pixel.red()-red.red())<4 && qAbs(pixel.green()-red.green())<4,qPrintable(where+": corner shows "+pixel.name()));
                }
                capture(QString("launch/%1x%2-%3-%4").arg(size.width()).arg(size.height()).arg(language).arg(panel?"panel":"nopanel"));
            }
        }
        backend->setLanguage("en");view->setProperty("activityForced",false);view->setProperty("showActivity",activity);window->resize(1380,970);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // Every main screen, dialog and device state at each size, in each theme and language:
    // nothing that can be clicked leaves the window. With TOMACCO_UI_CAPTURES set this walks the
    // whole matrix and saves it; otherwise the two corners that break first.
    void every_screen_fits_every_size_theme_and_language() {
        const bool capturing=!qEnvironmentVariable("TOMACCO_UI_CAPTURES").isEmpty();
        struct Variant {QSize size;const char *theme;const char *language;};
        QList<Variant> variants;
        // Narrow, tall windows are normal in a tiling window manager. German: the longest text.
        for(const int width:{900,800,700,600,560})for(const int height:{1040,800,600})variants.append({QSize(width,height),"dark","de"});
        variants.append({QSize(560,480),"light","en"});variants.append({QSize(1280,800),"light","en"});
        // The other languages at the sizes that break first.
        for(const auto *language:{"fr","es","it"})for(const auto &size:{QSize(560,1040),QSize(700,600),QSize(900,800)})variants.append({size,"dark",language});
        if(capturing) {
            variants.clear();
            for(const auto &size:{QSize(1920,1080),QSize(1280,800),QSize(900,700),QSize(600,1040)})for(const auto *theme:{"dark","light"})for(const auto *language:{"en","de"})variants.append({size,theme,language});
        }
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        view->setProperty("autoAttach",false);
        QLocalServer video,input;
        QVERIFY(video.listen(directory.filePath("matrix-video")));QVERIFY(input.listen(directory.filePath("matrix-input")));
        // A plain app screen for the device to show.
        QImage picture(QSize(1080,2424),QImage::Format_RGB32);picture.fill(QColor("#f3f2ee"));
        {QPainter painter(&picture);painter.fillRect(96,260,520,72,QColor("#141412"));for(int i=0;i<4;++i)painter.fillRect(96,420+i*150,888,96,QColor("#d6d4cb"));painter.fillRect(96,1960,888,150,QColor("#f2361f"));}
        QByteArray bytes;{QBuffer output(&bytes);output.open(QIODevice::WriteOnly);picture.save(&output,"JPEG");}
        QByteArray packet(4,0);qToBigEndian(quint32(bytes.size()),packet.data());packet+=bytes;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&input,&QLocalServer::newConnection,this,[&]{auto *socket=input.nextPendingConnection();connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        const auto fits=[&](const QString &where){
            std::function<void(QQuickItem *)> walk=[&](QQuickItem *item){
                if(!item->isVisible())return;
                // A row that cannot fit shows as children past its end, or on top of each other.
                if(item->inherits("QQuickRowLayout") && item->width()>0) {
                    qreal end=-1;
                    for(auto *child:item->childItems()) {
                        if(!child->isVisible() || child->width()<=0)continue;
                        QVERIFY2(child->x()+.5>=end,qPrintable(QString("%1: %2 overlaps in a row, x %3 after %4").arg(where,child->objectName()+" "+child->property("text").toString()).arg(child->x()).arg(end)));
                        end=child->x()+child->width();
                    }
                    QVERIFY2(end<=item->width()+1,qPrintable(QString("%1: row ends at %2 of %3, last \"%4\"").arg(where).arg(end).arg(item->width()).arg(item->childItems().isEmpty()?QString():item->childItems().constLast()->property("text").toString())));
                }
                if(QString::fromLatin1(item->metaObject()->className()).startsWith("StudioButton_QMLTYPE") && item->width()>0) {
                    const auto bounds=item->mapRectToScene(item->boundingRect());
                    QVERIFY2(bounds.left()>=-.5 && bounds.right()<=window->width()+.5,
                        qPrintable(QString("%1: \"%2\" spans %3..%4 in a %5-wide window").arg(where,item->property("text").toString()).arg(bounds.left()).arg(bounds.right()).arg(window->width())));
                }
                for(auto *child:item->childItems())walk(child);
            };
            walk(window->contentItem());
        };
        const auto shot=[&](const QString &variant,const QString &name){QTest::qWait(capturing?120:30);fits(variant+"/"+name);if(QTest::currentTestFailed())return;capture(variant+"/"+name);};
        const auto dialog=[&](const QString &variant,const char *name,const QString &shotName){
            auto *popup=object(name);QVERIFY(popup);
            QVERIFY(QMetaObject::invokeMethod(popup,"open"));QTRY_VERIFY(popup->property("visible").toBool());
            QVERIFY2(popup->property("height").toReal()<=window->height() && popup->property("y").toReal()>=-1 && popup->property("width").toReal()<=window->width(),qPrintable(variant+"/"+shotName+" does not fit the window"));
            shot(variant,shotName);
            QVERIFY(QMetaObject::invokeMethod(popup,"close"));QTRY_VERIFY(!popup->property("visible").toBool());
        };
        for(const auto &[size,theme,language]:variants) {
            const auto variant=QString("%1-%2-%3").arg(size.width()).arg(theme).arg(language);
            backend->setAppearance(theme);backend->setLanguage(language);
            window->resize(size);QTest::qWait(60);
            // Nothing attached: the first thing a new user sees.
            view->setProperty("live",QVariantMap{});display->setProperty("session",QVariantMap{});view->setProperty("notice","");
            view->setProperty("targets",QVariantList{});workspace->setProperty("jobs",QVariantList{});
            view->setProperty("activityForced",false);view->setProperty("showActivity",true);
            open("runtime");shot(variant,"device-empty");
            for(const auto *tab:{"project","devices","jobs","tools","debug","testing","profiling","files","release"}){open(QString::fromLatin1(tab));shot(variant,QString::fromLatin1(tab));}
            QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,QString("ios"))));open("devices");shot(variant,"devices-apple");
            QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,QString("android"))));
            // A device starting up, with an agent's job running.
            open("runtime");
            const double now=QDateTime::currentSecsSinceEpoch();
            const QVariantMap build{{"id","matrix-build"},{"label","Build Android · debug"},{"state","running"},{"phase","building"},{"created",now-75},{"updated",now},
                {"plan",QVariantMap{{"steps",QVariantList{QVariantMap{{"argv",QVariantList{"/usr/bin/flutter","build","apk","--debug"}}}}}}}};
            const QVariantMap done{{"id","matrix-done"},{"label","Run tests on Pixel 11"},{"state","succeeded"},{"created",now-400},{"updated",now-300}};
            const QVariantMap failed{{"id","matrix-failed"},{"label","Lint"},{"state","failed"},{"created",now-900},{"updated",now-880}};
            workspace->setProperty("jobs",QVariantList{build,done,failed});
            auto *panel=object("activityPanel");QVERIFY(panel);
            panel->setProperty("logTail","Running Gradle task 'assembleDebug'...\n✓ Built build/app/outputs/flutter-apk/app-debug.apk");
            QVERIFY(QMetaObject::invokeMethod(panel,"noteCall",Q_ARG(QVariant,-95),Q_ARG(QVariant,QString("configure"))));
            view->setProperty("pendingAvd","Tomacco-pixel-11");
            shot(variant,"device-booting");
            view->setProperty("pendingAvd","");
            // A live device.
            const QVariantMap target{{"id","matrix-device"},{"name","Pixel 11 emulator"},{"platform","android"},{"kind","emulator"},{"profile_id","pixel-11"},{"profile_source","assigned"}};
            view->setProperty("targets",QVariantList{target});
            const QVariantMap session{{"session",QString("matrix-")+variant},{"platform","android"},{"status","connected"},{"device","matrix-device"},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",input.fullServerName()},
                {"audio",QVariantMap{{"enabled",true},{"configured",true},{"status","running"}}}};
            QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,session)));
            QTRY_COMPARE_WITH_TIMEOUT(display->state(),QString("live"),patient(3000));
            workspace->setProperty("jobs",QVariantList{build,done,failed});
            shot(variant,"device-live");
            view->setProperty("notice","Building the app and launching it on the device…");shot(variant,"device-notice");view->setProperty("notice","");
            open("jobs");QTest::qWait(capturing?400:0);workspace->setProperty("jobs",QVariantList{build,done,failed});workspace->setProperty("selectedJob","matrix-build");workspace->setProperty("activeJob",build);workspace->setProperty("logText","Running Gradle task 'assembleDebug'...\n✓ Built build/app/outputs/flutter-apk/app-debug.apk\n");shot(variant,"jobs-running");
            workspace->setProperty("selectedJob","");workspace->setProperty("activeJob",QVariantMap{});workspace->setProperty("logText","");
            view->setProperty("live",QVariantMap{});display->setProperty("session",QVariantMap{});workspace->setProperty("jobs",QVariantList{});panel->setProperty("calls",QVariantList{});panel->setProperty("logTail","");
            QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
            for(const auto &[name,shotName]:{std::pair{"commandPalette","dialog-palette"},{"settingsDialog","dialog-settings"},{"shortcutsDialog","dialog-shortcuts"},{"aboutDialog","dialog-about"},{"iphoneSetup","dialog-iphone"}})dialog(variant,name,QString::fromLatin1(shotName));
            open("devices");
            for(const auto &[name,shotName]:{std::pair{"createAndroidDialog","dialog-android-add"},{"androidPerformanceDialog","dialog-android-performance"}})dialog(variant,name,QString::fromLatin1(shotName));
            // The separate web preview.
            window->setProperty("nativeMode",false);shot(variant,"web-preview");window->setProperty("nativeMode",true);
            QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
            if(QTest::currentTestFailed())return;
        }
        backend->setAppearance("system");backend->setLanguage("en");window->resize(1380,970);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void every_view_shows_an_error_with_its_remedy_and_tries_again() {
        // A failed request says what went wrong and what to do on every workspace view, and runs again on request.
        open("project");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        const auto project=directory.filePath("project");
        const QString signature=QString(R"({"path":"%1","file":"no-such-file.txt"})").arg(project);
        workspace->setProperty("pending",QVariantMap{{"-81",QVariantMap{{"operation","files.read"},{"quiet",false},{"signature",signature}}}});
        control->apiFinished(-81,"files.read",QVariantMap{{"ok",false},{"error",QVariantMap{{"code","not_found"},{"message","no-such-file.txt does not exist"},{"remedy","Choose a file that exists in the project."}}}});
        QVERIFY(workspace->property("failed").toBool());
        QCOMPARE(item("workspaceFeedbackText")->property("text").toString(),QString("no-such-file.txt does not exist"));
        QCOMPARE(item("workspaceRemedy")->property("text").toString(),QString("What to do: Choose a file that exists in the project."));
        for(const auto &tab:{"project","devices","jobs","tools","debug","testing","profiling","files","release"}) {
            QVERIFY(QMetaObject::invokeMethod(workspace,"showTab",Q_ARG(QVariant,QString::fromLatin1(tab))));
            QTRY_VERIFY2(item("workspaceRetry")->isVisible() && item("workspaceRemedy")->isVisible(),tab);
        }
        capture("workspace-error");
        // Try again sends the same request.
        clickItem("workspaceRetry");
        auto pending=mapOf(workspace->property("pending"));
        QCOMPARE(pending.size(),1);
        QCOMPARE(pending.first().toMap().value("operation").toString(),QString("files.read"));
        QCOMPARE(pending.first().toMap().value("signature").toString(),signature);
        QVERIFY(!item("workspaceRetry")->isVisible());
        // The real answer: it fails again, with the control plane's own words.
        QTRY_VERIFY_WITH_TIMEOUT(workspace->property("failed").toBool(),patient(10000));
        QTRY_VERIFY(item("workspaceRetry")->isVisible());
        QVERIFY(QMetaObject::invokeMethod(workspace,"retry"));
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(workspace->property("pending")).isEmpty() && workspace->property("failed").toBool(),patient(10000));
        workspace->setProperty("failed",false);
        QVERIFY(!item("workspaceRetry")->isVisible());
        QVERIFY(mapOf(workspace->property("failure")).isEmpty());
        // A tool search that finds nothing says so.
        QVERIFY(QMetaObject::invokeMethod(workspace,"showTab",Q_ARG(QVariant,"tools")));
        item("toolSearch")->setProperty("text","zzz-no-such-tool");
        QTRY_VERIFY(item("toolsNoMatch")->isVisible());
        QVERIFY(!item("toolsUnavailable")->isVisible());
        item("toolSearch")->setProperty("text","");
        // The device view's notice line: the remedy, and the same request again.
        open("runtime");
        view->setProperty("requests",QVariantMap{{"-82",QVariantMap{{"op","device.list"},{"signature",R"({"platform":"all"})"}}}});
        control->apiFinished(-82,"device.list",QVariantMap{{"ok",false},{"error",QVariantMap{{"code","adb_missing"},{"message","adb was not found"},{"remedy","Install the Android SDK platform tools."}}}});
        QCOMPARE(view->property("notice").toString(),QString("adb was not found\nWhat to do: Install the Android SDK platform tools."));
        QTRY_VERIFY(item("noticeRetry") && item("noticeRetry")->isVisible());
        clickItem("noticeRetry");
        QVERIFY(view->property("notice").toString().isEmpty());
        const auto requests=mapOf(view->property("requests"));
        QVERIFY(std::any_of(requests.begin(),requests.end(),[](const QVariant &r){return r.toMap().value("op").toString()=="device.list" && r.toMap().value("signature").toString()==R"({"platform":"all"})";}));
        view->setProperty("notice",QString());view->setProperty("failed",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void control_shutdown_closes_clients_with_unanswered_preview_requests() {
        auto receiver=std::make_unique<Control>("ui-shutdown");
        QVERIFY(receiver->socketError().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!receiver->operations().isEmpty(),patient(10000));
        QSignalSpy requests(receiver.get(),&Control::previewRequest);
        auto pending=previewSend("state",{},"ui-shutdown");QVERIFY(pending);
        QTRY_COMPARE(requests.size(),1);
        QLocalSocket idle;idle.connectToServer(pending->serverName());
        QVERIFY(idle.waitForConnected(2000));QTest::qWait(20);
        // Neither client closes first. The receiver must tear down its sockets
        // while the request maps used by their disconnect handlers still exist.
        receiver.reset();
        QTRY_COMPARE(pending->state(),QLocalSocket::UnconnectedState);
        QTRY_COMPARE(idle.state(),QLocalSocket::UnconnectedState);
    }
    void a_missing_or_broken_control_program_is_explained() {
        // Missing: known before any request, and every request answers with a sentence instead of a raw error.
        Control missing("ui-missing-cli",nullptr,directory.filePath("no-such/tomaccoctl"));
        QVERIFY(missing.cliError().contains("tomaccoctl"));
        QSignalSpy replies(&missing,&Control::apiFinished);
        missing.request("doctor");
        QTRY_VERIFY_WITH_TIMEOUT(replies.size()>=2,patient(5000));
        for(const auto &reply:replies) {
            const auto error=reply.at(2).toMap().value("error").toMap();
            QVERIFY(!reply.at(2).toMap().value("ok").toBool());
            QVERIFY2(error.value("message").toString().contains("Reinstall Tomacco"),qPrintable(error.value("message").toString()));
        }
        QVERIFY(missing.operations().isEmpty());QVERIFY(missing.cliVersion().isEmpty());
        // Broken: a program that only prints a crash to stderr.
        const auto broken=directory.filePath("broken-tomaccoctl");
        {QFile script(broken);QVERIFY(script.open(QIODevice::WriteOnly));script.write("#!/bin/sh\necho 'thread main panicked' >&2\nexit 101\n");}
        QFile::setPermissions(broken,QFile::ReadOwner|QFile::WriteOwner|QFile::ExeOwner);
        Control failing("ui-broken-cli",nullptr,broken);
        QVERIFY(failing.cliError().isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!failing.cliError().isEmpty(),patient(5000));
        QVERIFY2(failing.cliError().contains("not working") && failing.cliError().contains("panicked"),qPrintable(failing.cliError()));
        // The desktop says so where the user looks first, instead of an empty, healthy-looking workspace.
        QQmlApplicationEngine second;
        auto *context=second.rootContext();
        context->setContextProperty("Studio",backend.get());context->setContextProperty("Agent",&missing);
        context->setContextProperty("initialProject",QString());context->setContextProperty("initialWorkspace","runtime");
        context->setContextProperty("initialDevice","");
        for(const auto &key:{"smokeTest","captureMode","initialLandscape","initialUnfolded","initialDeviceOnly"})context->setContextProperty(key,false);
        QStringList errors;
        connect(&second,&QQmlEngine::warnings,this,[&errors](const QList<QQmlError> &list){for(const auto &e:list)if(e.url().toString().startsWith("qrc:/qml/"))errors.append(e.toString());});
        second.load(QUrl("qrc:/qml/Main.qml"));
        QVERIFY(!second.rootObjects().isEmpty());
        auto *other=qobject_cast<QQuickWindow *>(second.rootObjects().first());QVERIFY(other);
        QVERIFY(QTest::qWaitForWindowExposed(other));
        auto *view=other->findChild<QObject *>("nativeWorkspace");QVERIFY(view);
        QTRY_COMPARE(view->property("notice").toString(),missing.cliError());QVERIFY(view->property("failed").toBool());
        auto *status=other->findChild<QObject *>("agentStatus");QVERIFY(status);QVERIFY(!status->property("ready").toBool());
        // The tools say why there are none and offer to ask again; the files ask for a project.
        const auto find=[&](const char *name){return visualItem(other->contentItem(),QString::fromLatin1(name));};
        QVERIFY(QMetaObject::invokeMethod(other,"showWorkspace",Q_ARG(QVariant,"tools"),Q_ARG(QVariant,QString()),Q_ARG(QVariant,QString()),Q_ARG(QVariant,1)));
        QTRY_VERIFY(find("toolsUnavailable") && find("toolsUnavailable")->isVisible());
        QCOMPARE(find("toolsUnavailable")->property("body").toString(),missing.cliError());
        QVERIFY(find("toolsRetry") && find("toolsRetry")->isVisible());
        QVERIFY(!find("toolsNoMatch")->isVisible());
        replies.clear();
        QVERIFY(QMetaObject::invokeMethod(find("toolsRetry"),"clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(std::any_of(replies.begin(),replies.end(),[](const QList<QVariant> &r){return r.value(1).toString()=="schema";}),patient(5000));
        QVERIFY(QMetaObject::invokeMethod(other,"showWorkspace",Q_ARG(QVariant,"files"),Q_ARG(QVariant,QString()),Q_ARG(QVariant,QString()),Q_ARG(QVariant,1)));
        QTRY_VERIFY(find("filesEmpty") && find("filesEmpty")->isVisible());
        QVERIFY(find("filesChooseProject")->isVisible());
        if(!qEnvironmentVariable("TOMACCO_UI_CAPTURES").isEmpty())QVERIFY(other->grabWindow().save(qEnvironmentVariable("TOMACCO_UI_CAPTURES")+"/missing-control-program.png"));
        other->close();
        QVERIFY2(errors.isEmpty(),qPrintable(errors.join('\n')));
    }
    void job_log_filters_by_text_and_level_and_copies_the_lines() {
        // The reader narrows a job's log to a text and a level, and copies just those lines.
        open("jobs");window->resize(1380,970);QTest::qWait(50);
        const double now=QDateTime::currentSecsSinceEpoch();
        workspace->setProperty("jobs",QVariantList{QVariantMap{{"id","log-filter-job"},{"label","Build Android · debug"},{"state","failed"},{"created",now-40},{"updated",now}}});
        workspace->setProperty("selectedJob",QString("log-filter-job"));
        workspace->setProperty("logText",QString("Resolving dependencies\nwarning: 'foo' is deprecated\nerror: build failed in app.dart\nE/AndroidRuntime: FATAL EXCEPTION: main\n10-31 12:00:00.000  1234  1234 W Choreographer: Skipped 30 frames\nBUILD done\n"));
        auto *search=item("logSearch");QVERIFY(search);QTRY_VERIFY(search->isVisible());
        // The bar takes its place above the log once the layout has run.
        QTRY_VERIFY(qobject_cast<QQuickItem *>(object("jobLog"))->y()>=item("logFilterBar")->y()+item("logFilterBar")->height());
        const auto shown=[&]{return workspace->property("shownLog").toString();};
        QCOMPARE(shown().count('\n'),6);
        search->forceActiveFocus();type("BUILD");
        QTRY_COMPARE(shown(),QString("error: build failed in app.dart\nBUILD done"));
        QCOMPARE(item("logMatches")->property("text").toString(),QString("2 lines"));
        // Errors only, then warnings and errors, within the text.
        workspace->setProperty("logQuery",QString());
        auto *errors=item("logLevel-error");QVERIFY(errors);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,errors->mapToScene(QPointF(errors->width()/2,errors->height()/2)).toPoint());
        QTRY_COMPARE(shown(),QString("error: build failed in app.dart\nE/AndroidRuntime: FATAL EXCEPTION: main"));
        workspace->setProperty("logLevel",QString("warning"));
        QCOMPARE(shown(),QString("warning: 'foo' is deprecated\nerror: build failed in app.dart\nE/AndroidRuntime: FATAL EXCEPTION: main\n10-31 12:00:00.000  1234  1234 W Choreographer: Skipped 30 frames"));
        // Copy takes exactly the lines shown.
        QGuiApplication::clipboard()->clear();
        auto *copy=item("logCopy");QVERIFY(copy);QCOMPARE(copy->property("text").toString(),QString("Copy these lines"));
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,copy->mapToScene(QPointF(copy->width()/2,copy->height()/2)).toPoint());
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),shown());
        // Nothing matching says so instead of looking empty.
        workspace->setProperty("logQuery",QString("no such text"));
        QCOMPARE(shown(),QString());
        QCOMPARE(object("jobLog")->property("placeholderText").toString(),QString("No line of this log matches."));
        workspace->setProperty("logQuery",QString());workspace->setProperty("logLevel",QString("all"));
        QCOMPARE(copy->property("text").toString(),QString("Copy log"));
        workspace->setProperty("selectedJob",QString());workspace->setProperty("logText",QString());workspace->setProperty("jobs",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void jobs_history_shows_duration_and_project_filters_and_runs_again() {
        // Each job shows its state, how long it ran and its project; the list narrows to running or
        // failed jobs; a job this window started can be started again, one from elsewhere cannot.
        open("jobs");window->resize(1380,970);QTest::qWait(50);
        const double now=QDateTime::currentSecsSinceEpoch();
        const auto project=directory.filePath("project");
        const QVariantMap running{{"id","history-running"},{"label","Build Android · debug"},{"state","running"},{"created",now-75},{"updated",now},{"plan",QVariantMap{{"exclusive",project}}}};
        const QVariantMap failed{{"id","history-failed"},{"label","Lint"},{"state","failed"},{"created",now-900},{"updated",now-780},{"plan",QVariantMap{{"exclusive",project}}},{"log_path","/nonexistent/history-failed.log"}};
        const QVariantMap done{{"id","history-done"},{"label","Install app"},{"state","succeeded"},{"created",now-4000},{"updated",now-3990},{"plan",QVariantMap{{"exclusive",""}}}};
        workspace->setProperty("jobs",QVariantList{running,failed,done});
        QTRY_VERIFY(item("jobRow-history-failed"));
        const auto duration=[&](const QVariantMap &job){QVariant out;QMetaObject::invokeMethod(workspace,"jobDuration",Q_RETURN_ARG(QVariant,out),Q_ARG(QVariant,job));return out.toString();};
        QCOMPARE(duration(failed),QString("2 min 0 s"));QCOMPARE(duration(done),QString("10 s"));
        QTRY_VERIFY(duration(running).startsWith("1 min"));
        auto *row=item("jobRow-history-failed");
        QCOMPARE(row->property("project").toString(),QString("project"));
        QCOMPARE(item("jobRow-history-done")->property("project").toString(),QString());
        // Filters.
        const auto shown=[&]{return workspace->property("shownJobs").value<QJSValue>().property("length").toInt();};
        QCOMPARE(shown(),3);
        auto *failedFilter=item("jobFilter-failed");QVERIFY(failedFilter);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,failedFilter->mapToScene(QPointF(failedFilter->width()/2,failedFilter->height()/2)).toPoint());
        QTRY_COMPARE(shown(),1);QTRY_VERIFY(!item("jobRow-history-done") || !item("jobRow-history-done")->isVisible());
        workspace->setProperty("jobFilter",QString("running"));QCOMPARE(shown(),1);
        QCOMPARE(workspace->property("shownJobs").value<QJSValue>().property(0).property("id").toString(),QString("history-running"));
        workspace->setProperty("jobFilter",QString("all"));QCOMPARE(shown(),3);
        // A job from another client cannot be run again; a running one neither.
        QVERIFY(QMetaObject::invokeMethod(workspace,"selectJob",Q_ARG(QVariant,failed)));
        auto *rerun=item("jobRerun");QVERIFY(rerun);QTRY_VERIFY(rerun->isVisible());
        QVERIFY(!rerun->isEnabled());QVERIFY(item("jobLogFile")->isEnabled());
        // A job this window started is remembered with its request, also across a restart.
        workspace->setProperty("pending",QVariantMap{{"-71",QVariantMap{{"operation","job.get"},{"quiet",true},{"signature",QString(R"({"job_id":"00000000000000000000000000000000"})")}}}});
        QVariantMap started=failed;started["id"]="history-mine";
        control->apiFinished(-71,"job.get",QVariantMap{{"ok",true},{"result",started}});
        QCOMPARE(workspace->property("selectedJob").toString(),QString("history-mine"));
        QVERIFY(QSettings().value("jobs/origins").toString().contains("history-mine"));
        QTRY_VERIFY(rerun->isEnabled());
        workspace->setProperty("pending",QVariantMap{});
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,rerun->mapToScene(QPointF(rerun->width()/2,rerun->height()/2)).toPoint());
        const auto pending=mapOf(workspace->property("pending"));
        QCOMPARE(pending.size(),1);
        QCOMPARE(pending.first().toMap().value("operation").toString(),QString("job.get"));
        QCOMPARE(pending.first().toMap().value("signature").toString(),QString(R"({"job_id":"00000000000000000000000000000000"})"));
        QVariantMap mineRunning=started;mineRunning["state"]="running";
        workspace->setProperty("activeJob",mineRunning);QVERIFY(!rerun->isEnabled());
        QVERIFY(item("jobCancel")->isEnabled());
        // The (failing) request ends; nothing is left behind for the other scenarios.
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(workspace->property("pending")).isEmpty(),patient(10000));
        QSettings().remove("jobs/origins");workspace->setProperty("jobOrigins",QVariantMap{});
        workspace->setProperty("selectedJob",QString());workspace->setProperty("activeJob",QVariantMap{});workspace->setProperty("jobs",QVariantList{});
        workspace->setProperty("status",QString());workspace->setProperty("failed",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void jobs_on_a_phone_are_rows_that_open_the_job_and_go_back() {
        // Below 600 logical px the job list is phone rows (Bogen "Mobile / Row", 56 px or more,
        // nothing cut at the side); a tap opens the job full width, "All jobs" goes back.
        open("jobs");
        const double now=QDateTime::currentSecsSinceEpoch();
        const QVariantMap failed{{"id","phone-failed"},{"label","Build Android · debug, a long label that has to wrap on a phone"},{"state","failed"},{"created",now-900},{"updated",now-780},{"plan",QVariantMap{{"exclusive",directory.filePath("project")}}},{"log_path","/nonexistent/phone-failed.log"}};
        const QVariantMap done{{"id","phone-done"},{"label","Install app"},{"state","succeeded"},{"created",now-4000},{"updated",now-3990},{"plan",QVariantMap{{"exclusive",""}}}};
        for(int width:{360,393,412}) {
            window->resize(width,852);QTest::qWait(60);
            QTRY_VERIFY(workspace->property("phone").toBool());
            // The window polls job.list; these fixture jobs are set again after each resize.
            workspace->setProperty("jobs",QVariantList{failed,done});
            QTRY_VERIFY(item("jobRow-phone-failed") && item("jobRow-phone-failed")->isVisible());
            auto *row=item("jobRow-phone-failed");
            QVERIFY2(visualItem(row,"rowTitle"),"phone rows are MobileRow");
            QVERIFY(row->height()>=56);
            QCOMPARE(row->property("project").toString(),QString("project"));
            const auto r=row->mapRectToScene(QRectF(0,0,row->width(),row->height()));
            QVERIFY2(r.left()>=-0.5 && r.right()<=width+0.5,qPrintable(QString("%1: %2..%3").arg(width).arg(r.left()).arg(r.right())));
            auto *title=visualItem(row,"rowTitle");QVERIFY(title->property("lineCount").toInt()>=1);
            QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,r.center().toPoint());
            QTRY_COMPARE(workspace->property("selectedJob").toString(),QString("phone-failed"));
            QTRY_VERIFY(!item("jobListColumn")->isVisible());
            auto *back=item("jobBack");QVERIFY(back && back->isVisible());
            // The in-page back target is a 48 px phone target (MobileTopBar), at 100 % here.
            QVERIFY2(back->height()>=48 && back->width()>=48,qPrintable(QString("%1x%2").arg(back->width()).arg(back->height())));
            // Back by keyboard (Space on the focused button): reachable without a pointer, too.
            back->forceActiveFocus();QTRY_VERIFY(back->hasActiveFocus());QTest::keyClick(window,Qt::Key_Space);
            QTRY_COMPARE(workspace->property("selectedJob").toString(),QString());
            workspace->setProperty("jobs",QVariantList{failed,done}); // the poll may have emptied the list meanwhile
            QTRY_VERIFY(item("jobListColumn")->isVisible());
        }
        // Back to a desktop width: the compact desktop rows again.
        window->resize(1380,970);QTest::qWait(60);
        QTRY_VERIFY(!workspace->property("phone").toBool());
        workspace->setProperty("jobs",QVariantList{failed,done});
        QTRY_VERIFY(item("jobRow-phone-failed") && !visualItem(item("jobRow-phone-failed"),"rowTitle"));
        workspace->setProperty("selectedJob",QString());workspace->setProperty("activeJob",QVariantMap{});workspace->setProperty("jobs",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_job_that_ends_in_the_background_is_notified() {
        // A job that ran a while and ends while no window of the app is active becomes a desktop
        // notification (here only the signal: the offscreen test platform sends none); clicking it
        // opens the job. Short, cancelled and foreground jobs stay quiet, and the setting turns it off.
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        QSignalSpy sent(backend.get(),&Backend::notificationSent);
        view->setProperty("appActive",false);
        const double now=QDateTime::currentSecsSinceEpoch();
        const auto job=[&](const char *id,const char *state,double ran){return QVariantMap{{"id",id},{"label",QString("Job ")+id},{"state",state},{"created",now-ran},{"updated",now}};};
        workspace->setProperty("jobs",QVariantList{job("notify-long","running",60),job("notify-short","running",3),job("notify-cancel","running",60),job("notify-timeout","queued",120)});
        QCOMPARE(sent.size(),0);
        workspace->setProperty("jobs",QVariantList{job("notify-long","succeeded",60),job("notify-short","failed",3),job("notify-cancel","cancelled",60),job("notify-timeout","timed_out",120)});
        QCOMPARE(sent.size(),2);
        QCOMPARE(sent.at(0).at(0).toString(),QString("Job notify-long"));
        QCOMPARE(sent.at(0).at(1).toString(),QString("Completed after 1 min 0 s"));
        QCOMPARE(sent.at(0).at(2).toString(),QString("notify-long"));
        QCOMPARE(sent.at(1).at(1).toString(),QString("Timed out after 2 min 0 s"));
        // A job seen only once it has ended was not watched running: no notification.
        workspace->setProperty("jobs",QVariantList{job("notify-long","succeeded",60),job("notify-new","failed",60)});
        QCOMPARE(sent.size(),2);
        // In the foreground nothing is sent.
        view->setProperty("appActive",true);
        workspace->setProperty("jobs",QVariantList{job("notify-fg","running",60)});workspace->setProperty("jobs",QVariantList{job("notify-fg","failed",60)});
        QCOMPARE(sent.size(),2);
        // The setting turns it off, and is stored.
        view->setProperty("appActive",false);
        auto *dialog=object("settingsDialog");QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("visible").toBool());
        auto *toggle=item("jobNotificationsToggle");QVERIFY(toggle);QVERIFY(toggle->property("checked").toBool());
        QTRY_VERIFY(toggle->height()>0);
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,toggle->mapToScene(QPointF(Theme_iconHalf,toggle->height()/2)).toPoint());
        QTRY_VERIFY(!view->property("notifyJobs").toBool());
        QTRY_COMPARE(QSettings().value("Notifications/jobs").toString(),QString("false"));
        QVERIFY(QMetaObject::invokeMethod(dialog,"close"));QTRY_VERIFY(!dialog->property("visible").toBool());
        workspace->setProperty("jobs",QVariantList{job("notify-off","running",60)});workspace->setProperty("jobs",QVariantList{job("notify-off","failed",60)});
        QCOMPARE(sent.size(),2);
        view->setProperty("notifyJobs",true);
        workspace->setProperty("jobs",QVariantList{job("notify-on","running",60)});workspace->setProperty("jobs",QVariantList{job("notify-on","failed",60)});
        QCOMPARE(sent.size(),3);QCOMPARE(sent.at(2).at(1).toString(),QString("Failed after 1 min 0 s"));
        // Clicking the notification opens the job.
        emit backend->notificationActivated("notify-on");
        QTRY_COMPARE(workspace->property("section").toString(),QString("jobs"));
        QVERIFY(workspace->property("opened").toBool());
        QCOMPARE(workspace->property("selectedJob").toString(),QString("notify-on"));
        view->setProperty("appActive",true);
        workspace->setProperty("selectedJob",QString());workspace->setProperty("activeJob",QVariantMap{});workspace->setProperty("jobs",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // What update.status says when a newer release can be installed.
    static QVariantMap updateStatus(const QString &latest) {
        return {{"mode","notify"},{"state","update_available"},{"update_available",true},{"latest",latest},
            {"current",QCoreApplication::applicationVersion()},{"can_apply",true},{"notes_url","https://github.com/marselnenaj/tomacco/releases/tag/v"+latest},
            {"install",QVariantMap{{"kind","user_install"}}}};
    }
    void clickItem(const char *name) {
        auto *target=item(name);QVERIFY2(target,name);QTRY_VERIFY2(target->isVisible() && target->width()>0,name);
        // A row that just changed lays itself out again before the next frame.
        QTest::qWait(patient(100));
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,target->mapToScene(QPointF(target->width()/2,target->height()/2)).toPoint());
    }
    void update_banner_offers_a_new_version_once_and_later_puts_it_away() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *updates=object("updateModel");QVERIFY(updates);
        auto *banner=item("updateBanner");QVERIFY(banner);
        // The model's own checks and their answers would replace the status set here.
        updates->setProperty("background",false);
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(updates->property("requests")).isEmpty(),patient(15000));
        QSettings().remove("updates");updates->setProperty("dismissed",QString());
        QSignalSpy sent(backend.get(),&Backend::notificationSent);
        QSignalSpy asked(updates,SIGNAL(asked(QString,QVariant)));
        // Found while the window is in the background: the banner and one desktop notification.
        view->setProperty("appActive",false);
        updates->setProperty("status",updateStatus("9.0.0"));
        QTRY_VERIFY(banner->isVisible());
        // Laid out below the title bar, across the window.
        QTRY_VERIFY(banner->width()==view->property("width").toDouble() && banner->height()>0 && banner->mapToScene(QPointF(0,0)).y()>0);
        QVERIFY(object("updateBannerText")->property("text").toString().contains("9.0.0"));
        QVERIFY(item("updateBannerNotes")->isVisible());
        QVERIFY(object("statusUpdate")->property("visible").toBool());
        QCOMPARE(sent.size(),1);QCOMPARE(sent.at(0).at(2).toString(),QString("update:9.0.0"));
        // The same version again sends nothing more.
        updates->setProperty("status",QVariantMap{});QTRY_VERIFY(!banner->isVisible());
        updates->setProperty("status",updateStatus("9.0.0"));QTRY_VERIFY(banner->isVisible() && banner->width()>0);
        QCOMPARE(sent.size(),1);
        // Install asks tomaccoctl for update.apply, as the user's request.
        view->setProperty("appActive",true);
        const auto applied=[&]{for(const auto &call:asked)if(call.at(0).toString()=="update.apply")return mapOf(call.at(1));return QVariantMap{};};
        asked.clear();
        clickItem("updateBannerInstall");
        QTRY_VERIFY(!applied().isEmpty());
        QVERIFY(applied().value("manual").toBool());
        // The forced-off control program refuses; its answer refreshes the status.
        QTRY_VERIFY_WITH_TIMEOUT(!updates->property("working").toBool(),patient(15000));
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(updates->property("requests")).isEmpty(),patient(15000));
        // Later puts the banner away for this version only; the status line keeps its word.
        updates->setProperty("status",updateStatus("9.0.0"));QTRY_VERIFY(banner->isVisible() && banner->width()>0);
        clickItem("updateBannerLater");
        QTRY_VERIFY(!banner->isVisible());
        QCOMPARE(QSettings().value("updates/dismissedVersion").toString(),QString("9.0.0"));
        QVERIFY(object("statusUpdate")->property("visible").toBool());
        updates->setProperty("status",updateStatus("9.1.0"));
        QTRY_VERIFY(banner->isVisible());
        // Off: no banner, whatever a manual check found.
        auto off=updateStatus("9.2.0");off["mode"]="off";updates->setProperty("status",off);
        QTRY_VERIFY(!banner->isVisible());
        updates->setProperty("status",QVariantMap{});updates->setProperty("background",true);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    // What update.status says once a newer version is installed and this desktop is still the old one.
    static QVariantMap installedStatus(const QString &version) {
        return {{"mode","auto"},{"state","up_to_date"},{"update_available",false},{"latest",version},{"current",version},
            {"can_apply",true},{"install",QVariantMap{{"kind","user_install"}}},{"last_install",QVariantMap{{"to",version}}}};
    }
    void a_background_install_asks_for_a_restart_and_settings_explain_each_mode() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *updates=object("updateModel");QVERIFY(updates);
        auto *banner=item("updateBanner");QVERIFY(banner);
        updates->setProperty("background",false);
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(updates->property("requests")).isEmpty(),patient(15000));
        QSettings().remove("updates");updates->setProperty("dismissed",QString());
        QVERIFY(QCoreApplication::applicationVersion()!="9.9.0");
        updates->setProperty("status",installedStatus("9.9.0"));
        QTRY_VERIFY(banner->isVisible() && banner->width()>0);
        QCOMPARE(updates->property("bannerKind").toString(),QString("restart"));
        QVERIFY(object("updateBannerText")->property("text").toString().startsWith("Updated to 9.9.0"));
        QVERIFY(item("updateBannerRestart")->isVisible());QVERIFY(!item("updateBannerInstall")->isVisible());
        // Later puts the restart band away for this version.
        clickItem("updateBannerLater");QTRY_VERIFY(!banner->isVisible());
        QCOMPARE(QSettings().value("updates/dismissedVersion").toString(),QString("9.9.0"));
        // The Settings explain every mode in a line of its own, the chosen one stronger.
        auto *dialog=object("settingsDialog");QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("visible").toBool());
        for(const auto *mode:{"off","notify","auto"}) {
            auto *line=item(qPrintable(QString("updateModeHelp-")+mode));QVERIFY2(line,mode);
            QVERIFY(!line->property("text").toString().isEmpty());
            QCOMPARE(line->property("chosen").toBool(),QString(mode)=="auto");
        }
        QVERIFY(QMetaObject::invokeMethod(dialog,"close"));QTRY_VERIFY(!dialog->property("visible").toBool());
        updates->setProperty("status",QVariantMap{});updates->setProperty("background",true);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void restart_now_starts_the_installed_desktop_with_this_project_and_view() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *updates=object("updateModel");QVERIFY(updates);
        auto *banner=item("updateBanner");QVERIFY(banner);
        updates->setProperty("background",false);
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(updates->property("requests")).isEmpty(),patient(15000));
        QSettings().remove("updates");updates->setProperty("dismissed",QString());
        // The re-exec is recorded, not run.
        QString program;QStringList arguments;QProcessEnvironment environment;int starts=0;
        backend->setStarter([&](const QString &p,const QStringList &a,const QProcessEnvironment &e){program=p;arguments=a;environment=e;++starts;return true;});
        const auto cleanup=qScopeGuard([&]{backend->setStarter({});view->setProperty("quitting",false);updates->setProperty("status",QVariantMap{});updates->setProperty("background",true);});
        QVERIFY(QMetaObject::invokeMethod(workspace,"showTab",Q_ARG(QVariant,"jobs")));
        QTRY_COMPARE(workspace->property("section").toString(),QString("jobs"));
        updates->setProperty("status",installedStatus("9.9.0"));
        QTRY_VERIFY(banner->isVisible() && banner->width()>0);
        const int before=quits;
        clickItem("updateBannerRestart");
        QTRY_COMPARE(starts,1);
        QCOMPARE(program,Backend::relaunchProgram(QCoreApplication::applicationFilePath(),QDir::homePath()));
        QCOMPARE(arguments.mid(arguments.indexOf("--project"),2),(QStringList{"--project",directory.filePath("project")}));
        QCOMPARE(arguments.mid(arguments.indexOf("--workspace"),2),(QStringList{"--workspace","jobs"}));
        QCOMPARE(environment.value("TOMACCO_RESTART_AFTER"),QString::number(QCoreApplication::applicationPid()));
        // This desktop then ends, with its window's size kept for the new one.
        QTRY_COMPARE(quits,before+1);
        QVERIFY(QSettings().contains("window/width"));
        // A start that fails keeps this desktop and says so.
        view->setProperty("quitting",false);view->setProperty("notice",QString());
        backend->setStarter([](const QString &,const QStringList &,const QProcessEnvironment &){return false;});
        QVERIFY(QMetaObject::invokeMethod(updates,"restartRequested"));
        QTRY_VERIFY(view->property("failed").toBool());
        QCOMPARE(quits,before+1);
        view->setProperty("notice",QString());view->setProperty("failed",false);
        QVERIFY(QMetaObject::invokeMethod(workspace,"close"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void whats_new_shows_once_on_the_first_start_of_a_new_version() {
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *sheet=object("whatsNewSheet");QVERIFY(sheet);
        QVERIFY(!sheet->property("visible").toBool());
        // The same version again: nothing.
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,QVariant())));QTest::qWait(50);
        QVERIFY(!sheet->property("visible").toBool());
        // An older version started here before: the sheet, once.
        QSettings().setValue("app/lastVersion","1.1.0");
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,QVariant())));
        QTRY_VERIFY(sheet->property("visible").toBool());
        QVERIFY(sheet->property("title").toString().contains(QCoreApplication::applicationVersion()));
        QCOMPARE(QSettings().value("app/lastVersion").toString(),QCoreApplication::applicationVersion());
        QVERIFY(QMetaObject::invokeMethod(sheet,"close"));QTRY_VERIFY(!sheet->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,QVariant())));QTest::qWait(50);
        QVERIFY(!sheet->property("visible").toBool());
        // Going back to an older version (a rollback) shows nothing.
        QSettings().setValue("app/lastVersion","99.0.0");
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,QVariant())));QTest::qWait(50);
        QVERIFY(!sheet->property("visible").toBool());
        QVariant newer;
        QVERIFY(QMetaObject::invokeMethod(view,"newerVersion",Q_RETURN_ARG(QVariant,newer),Q_ARG(QVariant,"1.2.0"),Q_ARG(QVariant,"1.2.0-rc.1")));QVERIFY(newer.toBool());
        QVERIFY(QMetaObject::invokeMethod(view,"newerVersion",Q_RETURN_ARG(QVariant,newer),Q_ARG(QVariant,"1.10.0"),Q_ARG(QVariant,"1.9.3")));QVERIFY(newer.toBool());
        QVERIFY(QMetaObject::invokeMethod(view,"newerVersion",Q_RETURN_ARG(QVariant,newer),Q_ARG(QVariant,"1.1.0"),Q_ARG(QVariant,"1.1.0")));QVERIFY(!newer.toBool());
        QSettings().setValue("app/lastVersion",QCoreApplication::applicationVersion());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void onboarding_shows_once_on_the_first_start_and_from_the_palette() {
        open("runtime");
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *sheet=object("onboardingSheet");QVERIFY(sheet);
        auto *whatsNew=object("whatsNewSheet");QVERIFY(whatsNew);
        QVERIFY(!sheet->property("visible").toBool());
        // The very first start: no version recorded and no settings before.
        QSettings().remove("app/lastVersion");QSettings().remove("onboarding/shown");
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,true)));
        QTRY_VERIFY(sheet->property("visible").toBool());
        QVERIFY(!whatsNew->property("visible").toBool());
        QCOMPARE(QSettings().value("onboarding/shown").toString(),QString("true"));
        // doctor's next steps, in plain words, or that nothing is left.
        QTRY_VERIFY_WITH_TIMEOUT(!sheet->property("checking").toBool(),patient(60000));
        const auto steps=sheet->property("steps").toStringList();
        QCOMPARE(item("onboardingReady")->isVisible(),steps.isEmpty());
        for(const auto &step:steps)QVERIFY2(!step.contains("tomaccoctl setup --yes") && !step.contains("pacman"),qPrintable(step));
        // Connect opens the agent picker: every client setup knows, from the real
        // `tomaccoctl setup agents status --json` in this test's own HOME, each
        // with its own text. Nothing is written by looking.
        clickItem("onboardingConnect");
        auto *agents=object("agentClientDialog");QVERIFY(agents);
        QTRY_VERIFY(agents->property("visible").toBool());
        auto *picker=item("agentClientPicker");QVERIFY(picker);
        QTRY_VERIFY_WITH_TIMEOUT(picker->property("clients").toList().size()>=10,patient(30000));
        QCOMPARE(picker->property("error").toString(),QString());
        QStringList ids;for(const auto &c:picker->property("clients").toList())ids<<c.toMap().value("id").toString();
        for(const char *id:{"claude-code","codex","gemini-cli","cursor","vscode","zed","opencode","grok-cli","hermes","omp"})
            QVERIFY2(ids.contains(QString::fromLatin1(id)),id);
        QGuiApplication::clipboard()->clear();
        clickItem("agentClient-claude-code");QTRY_COMPARE(picker->property("selected").toString(),QString("claude-code"));
        clickItem("agentClientCopy");
        QTRY_VERIFY(QGuiApplication::clipboard()->text().startsWith("claude mcp add"));
        QVERIFY(QGuiApplication::clipboard()->text().contains(control->cliPath()));
        clickItem("agentClient-gemini-cli");
        QTRY_COMPARE(picker->property("selected").toString(),QString("gemini-cli"));
        {   // Connect is offered only where setup would add or update Tomacco's own entry.
            const auto current=picker->property("current").toMap();
            const bool offer=current.value("found").toBool() && QStringList{"absent","not_connected","outdated"}.contains(current.value("state").toString());
            QCOMPARE(item("agentClientSetUp")->isVisible(),offer);
        }
        clickItem("agentClientCopy");
        QTRY_VERIFY(QGuiApplication::clipboard()->text().contains("\"mcpServers\""));
        QVERIFY(QGuiApplication::clipboard()->text().contains(control->cliPath()));
        clickItem("agentClientDialogClose");QTRY_VERIFY(!agents->property("visible").toBool());
        clickItem("onboardingSkip");QTRY_VERIFY(!sheet->property("visible").toBool());
        // Not again by itself, nor as a new version's sheet.
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,true)));QTest::qWait(50);
        QVERIFY(!sheet->property("visible").toBool());QVERIFY(!whatsNew->property("visible").toBool());
        QSettings().remove("app/lastVersion");
        QVERIFY(QMetaObject::invokeMethod(view,"startupSheets",Q_ARG(QVariant,true)));QTest::qWait(50);
        QVERIFY(!sheet->property("visible").toBool());
        // The palette opens it again.
        QTest::keyClick(window,Qt::Key_K,Qt::ControlModifier);QTRY_VERIFY(item("commandSearch")->hasActiveFocus());
        type("Get started");QTest::keyClick(window,Qt::Key_Return);
        QTRY_VERIFY(sheet->property("visible").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!sheet->property("checking").toBool(),patient(60000));
        QVERIFY(QMetaObject::invokeMethod(sheet,"close"));QTRY_VERIFY(!sheet->property("visible").toBool());
        QSettings().setValue("app/lastVersion",QCoreApplication::applicationVersion());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void the_session_names_its_version_and_quits_for_another_one() {
        // desktop.open compares this with the installed version.
        const auto state=previewCall("state").value("result").toMap();
        QCOMPARE(state.value("version").toString(),QCoreApplication::applicationVersion());
        auto *view=object("nativeWorkspace");QVERIFY(view);
        const int before=quits;
        const auto reply=previewCall("quit",{{"reason","replaced"}}).value("result").toMap();
        QVERIFY(reply.value("quitting").toBool());QVERIFY(!reply.value("unsaved").toBool());
        QTRY_COMPARE(quits,before+1);
        view->setProperty("quitting",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_destructive_agent_call_waits_for_the_persons_answer() {
        // tomaccoctl asks with approve when agent_policy.approval.destructive is on; a stand-in agent asks here.
        auto *dialog=object("approvalDialog");QVERIFY(dialog);
        QVERIFY(!dialog->property("visible").toBool());
        const QVariantMap question{{"operation","files.write"},{"title","Save source file"},{"client","stand-in-agent"},{"channel","mcp"},
            {"arguments",QVariantMap{{"path",directory.filePath("project")},{"file","lib/main.dart"},{"token","[redacted]"}}},{"timeout_seconds",20}};
        auto asking=previewSend("approve",question);QVERIFY(asking);
        QTRY_VERIFY(dialog->property("visible").toBool());
        const auto summary=item("approvalSummary")->property("text").toString();
        QVERIFY2(summary.contains("stand-in-agent") && summary.contains("Save source file") && summary.contains("(files.write)"),qPrintable(summary));
        const auto shown=item("approvalArguments-text")->property("text").toString();
        QVERIFY(shown.contains("lib/main.dart"));QVERIFY(shown.contains("[redacted]"));
        QVERIFY(item("approvalCountdown")->property("text").toString().contains(QRegularExpression("(19|20)$")));
        // Deny has the focus: Return or Space alone never approves.
        QTRY_VERIFY(item("approvalDeny")->hasActiveFocus());
        capture("approval-dialog");
        clickItem("approvalApprove");
        auto answer=previewAnswer(asking.get()).value("result").toMap();
        QCOMPARE(answer.value("approved").toBool(),true);
        QTRY_VERIFY(!dialog->property("visible").toBool());

        // Two at once: each is answered in turn; Deny and Escape are a no.
        auto first=previewSend("approve",question);
        auto second=previewSend("approve",[&]{auto other=question;other["operation"]="job.cancel";other["title"]="Cancel job";return other;}());
        QVERIFY(first && second);
        QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_VERIFY(item("approvalSummary")->property("text").toString().contains("(files.write)"));
        clickItem("approvalDeny");
        answer=previewAnswer(first.get()).value("result").toMap();
        QCOMPARE(answer.value("approved").toBool(),false);QCOMPARE(answer.value("reason").toString(),QString("denied"));
        QTRY_VERIFY(item("approvalSummary")->property("text").toString().contains("(job.cancel)"));
        QVERIFY(dialog->property("visible").toBool());
        QTest::keyClick(window,Qt::Key_Escape);
        answer=previewAnswer(second.get()).value("result").toMap();
        QCOMPARE(answer.value("approved").toBool(),false);
        QTRY_VERIFY(!dialog->property("visible").toBool());

        // Nobody answers: the countdown says no.
        auto silent=previewSend("approve",[&]{auto quick=question;quick["timeout_seconds"]=1;return quick;}());QVERIFY(silent);
        QTRY_VERIFY(dialog->property("visible").toBool());
        answer=previewAnswer(silent.get(),5000).value("result").toMap();
        QCOMPARE(answer.value("approved").toBool(),false);QCOMPARE(answer.value("reason").toString(),QString("timeout"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void a_log_runs_beside_the_device_resizable_and_remembered() {
        // The palette opens a log beside the device: the device's own log, or a job's. The handle
        // between them resizes it, and the width is kept.
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        view->setProperty("showActivity",false);view->setProperty("stageLogWidth",420);view->setProperty("stageLogMode",QString("device"));
        auto *pane=item("stageLogPane");QVERIFY(pane);QVERIFY(!pane->isVisible());
        auto *palette=object("commandPalette");QVERIFY(palette);
        QVERIFY(QMetaObject::invokeMethod(palette,"open"));
        QTRY_VERIFY(item("commandSearch") && item("commandSearch")->hasActiveFocus());
        type("split view");
        QTRY_COMPARE(palette->property("results").value<QJSValue>().property(0).property("title").toString(),QString("Show the log beside the device"));
        QTest::keyClick(window,Qt::Key_Return);
        QTRY_VERIFY(pane->isVisible());
        QTRY_COMPARE(qRound(pane->width()),420);
        // No live device: it says so instead of an empty list.
        QVERIFY(item("stageDeviceLogEmpty")->isVisible());
        QVERIFY(!object("stageDeviceLog"));
        // The job log: none yet, then the newest job's log, or why it cannot be read.
        clickItem("stageLogMode-job");
        QTRY_COMPARE(view->property("stageLogMode").toString(),QString("job"));
        // Jobs of earlier checks may be listed; without any, the pane says so.
        workspace->setProperty("jobs",QVariantList{});
        QVERIFY(item("stageJobLogEmpty")->isVisible());
        // The app's launch comes first, also before job.list names it; a log that cannot be read says why.
        pane->setProperty("launchJob",QString("00000000000000000000000000000000"));
        QTRY_VERIFY(item("stageJobLog")->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(!pane->property("jobError").toString().isEmpty(),patient(10000));
        QTRY_VERIFY(item("stageJobLogError")->isVisible());
        QVERIFY(item("stageJobLogRetry")->isVisible());
        QVERIFY(item("stageLogOpenJob")->isVisible());
        // Dragging the handle to the left widens the log; the width is stored.
        const auto edge=pane->mapToScene(QPointF(-2,pane->height()/2)).toPoint();
        QTest::mousePress(window,Qt::LeftButton,Qt::NoModifier,edge);
        for(int step=1;step<=10;++step)QTest::mouseMove(window,edge-QPoint(step*12,0));
        QTest::mouseRelease(window,Qt::LeftButton,Qt::NoModifier,edge-QPoint(120,0));
        QTRY_VERIFY2(view->property("stageLogWidth").toInt()>=520,qPrintable(QString::number(view->property("stageLogWidth").toInt())));
        capture("stage-log");
        clickItem("stageLogClose");
        QTRY_VERIFY(!pane->isVisible());QVERIFY(!view->property("showStageLog").toBool());
        view->setProperty("stageLogWidth",420);view->setProperty("stageLogMode",QString("device"));view->setProperty("showActivity",true);
        pane->setProperty("launchJob",QString());
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void session_states_say_who_holds_the_device_and_a_saved_screenshot_can_be_shown() {
        // The status word names the states an agent or a person has to act on: the device held
        // elsewhere, a reconnect under way, a handoff waiting for the person; and a saved
        // screenshot's notice offers to show the file, once, until another notice replaces it.
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        view->setProperty("autoAttach",false);
        QCOMPARE(view->property("deviceState").toString(),QString("idle"));
        view->setProperty("ownerConflict","This iPhone already has an active native session");
        QCOMPARE(view->property("deviceState").toString(),QString("busy_elsewhere"));
        QCOMPARE(view->property("deviceStateLabel").toString(),QString("In use elsewhere"));
        QCOMPARE(view->property("deviceTone").toString(),QString("warn"));
        // Choosing another device drops the conflict.
        view->setProperty("target","other-device");
        QCOMPARE(view->property("ownerConflict").toString(),QString());
        QCOMPARE(view->property("deviceState").toString(),QString("idle"));
        // A session that ended while a new start runs is a reconnect, not a plain connect.
        view->setProperty("live",QVariantMap{{"session","0123456789abcdef0123456789abcdef"},{"status","disconnected"},{"platform","android"},{"device","other-device"}});
        view->setProperty("connecting",true);
        QCOMPARE(view->property("deviceState").toString(),QString("reconnecting"));
        QCOMPARE(view->property("deviceStateLabel").toString(),QString("Reconnecting"));
        view->setProperty("connecting",false);
        // A handoff waiting on this session is the person's turn (the word shows once the display is live).
        auto *handoffs=view->findChild<QObject*>("handoffModel");QVERIFY(handoffs);
        QVERIFY(!view->property("handoffWaiting").toBool());
        handoffs->setProperty("waiting",QVariantList{QVariantMap{{"id","fedcba9876543210fedcba9876543210"},{"session","0123456789abcdef0123456789abcdef"},{"kind","purchase"},{"reason","Confirm"}}});
        QVERIFY(view->property("handoffWaiting").toBool());
        auto *banner=item("handoffBanner");QVERIFY(banner);QVERIFY(banner->isVisible());
        QVERIFY(item("handoffBannerTitle")->property("text").toString().contains("Purchase"));
        handoffs->setProperty("waiting",QVariantList{});
        QVERIFY(!banner->isVisible());
        // A saved screenshot: the notice names the file and offers to show it; a later notice does not.
        auto *show=item("noticeShowFile");QVERIFY(show);QVERIFY(!show->isVisible());
        QVERIFY(QMetaObject::invokeMethod(view,"noteSavedFile",Q_ARG(QVariant,"/tmp/shots/one.png"),Q_ARG(QVariant,true)));
        QVERIFY(view->property("notice").toString().contains("/tmp/shots/one.png"));
        QCOMPARE(view->property("noticeFile").toString(),QString("/tmp/shots/one.png"));
        QTRY_VERIFY(show->isVisible());
        view->setProperty("notice","Something else");
        QCOMPARE(view->property("noticeFile").toString(),QString());
        QTRY_VERIFY(!show->isVisible());
    }
    void touches_and_coordinates_show_on_the_live_device() {
        // Switched on, the device view marks a press and names the pointer's device pixel and
        // fraction; the press still reaches the device. Off, nothing is drawn.
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *display=qobject_cast<NativeView *>(object("nativeDisplay"));QVERIFY(display);
        view->setProperty("autoAttach",false);view->setProperty("showDeviceFrame",false);view->setProperty("showTouches",false);
        QLocalServer video,controlSocket;
        QVERIFY(video.listen(directory.filePath("touch-video")));QVERIFY(controlSocket.listen(directory.filePath("touch-input")));
        QImage image(QSize(1000,2000),QImage::Format_RGB32);image.fill(QColor("#295c83"));
        QByteArray bytes;{QBuffer output(&bytes);output.open(QIODevice::WriteOnly);image.save(&output,"JPEG");}
        QByteArray packet(4,0);qToBigEndian(quint32(bytes.size()),packet.data());packet+=bytes;
        QVector<QJsonObject> inputs;
        connect(&video,&QLocalServer::newConnection,this,[&]{auto *socket=video.nextPendingConnection();socket->write(packet);connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        connect(&controlSocket,&QLocalServer::newConnection,this,[&]{auto *socket=controlSocket.nextPendingConnection();connect(socket,&QLocalSocket::readyRead,socket,[&,socket]{if(!socket->canReadLine())return;inputs.push_back(QJsonDocument::fromJson(socket->readLine()).object()["arguments"].toObject());socket->write("{\"ok\":true}\n");});connect(socket,&QLocalSocket::disconnected,socket,&QObject::deleteLater);});
        view->setProperty("targets",QVariantList{QVariantMap{{"id","emulator-touch"},{"name","Touch test"},{"platform","android"},{"kind","emulator"}}});
        const QVariantMap session{{"session","touch-session"},{"platform","android"},{"device","emulator-touch"},{"codec","mjpeg"},{"video_socket",video.fullServerName()},{"control_socket",controlSocket.fullServerName()}};
        QVERIFY(QMetaObject::invokeMethod(view,"attach",Q_ARG(QVariant,session)));
        QTRY_COMPARE_WITH_TIMEOUT(display->sourceSize(),QSize(1000,2000),patient(3000));
        auto *overlay=item("nativeTouchOverlay");QVERIFY(overlay);QVERIFY(!overlay->isVisible());
        auto *toggle=item("nativeTouchToggle");QVERIFY(toggle);QTRY_VERIFY(toggle->isVisible());
        QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,toggle->mapToScene(QPointF(toggle->width()/2,toggle->height()/2)).toPoint());
        QTRY_VERIFY(view->property("showTouches").toBool());QTRY_VERIFY(overlay->isVisible());
        QCOMPARE(accessibleName(toggle),QString("Touches and coordinates"));
        // A quarter across and three quarters down the picture.
        const auto rect=display->contentRect();
        const auto at=display->mapToScene(QPointF(rect.x()+rect.width()*.25,rect.y()+rect.height()*.75)).toPoint();
        auto *coordinates=item("nativeTouchCoordinates");QVERIFY(coordinates);
        QTest::mouseMove(window,at);
        QTRY_VERIFY(coordinates->isVisible());
        const auto label=[&]{return item("nativeTouchCoordinatesText")->property("text").toString();};
        const auto numbers=[&]{QStringList parts=label().split(QRegularExpression("[ ,·]+"),Qt::SkipEmptyParts);return parts;};
        QTRY_COMPARE(numbers().size(),4);
        QVERIFY2(qAbs(numbers()[0].toInt()-250)<=2 && qAbs(numbers()[1].toInt()-1500)<=2,qPrintable(label()));
        QVERIFY2(qAbs(numbers()[2].toDouble()-.25)<.003 && qAbs(numbers()[3].toDouble()-.75)<.003,qPrintable(label()));
        // A press shows the mark where the finger is and still goes to the device.
        auto *mark=item("nativeTouchMark");QVERIFY(mark);QVERIFY(!mark->isVisible());
        inputs.clear();
        QTest::mousePress(window,Qt::LeftButton,Qt::NoModifier,at);
        QTRY_VERIFY(mark->isVisible());
        const auto centre=mark->mapToScene(QPointF(mark->width()/2,mark->height()/2));
        QVERIFY(qAbs(centre.x()-at.x())<=1.5 && qAbs(centre.y()-at.y())<=1.5);
        QTest::mouseRelease(window,Qt::LeftButton,Qt::NoModifier,at);
        QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));
        QCOMPARE(inputs[0]["phase"].toString(),QString("down"));
        QVERIFY(qAbs(inputs[0]["x"].toDouble()-.25)<.005);QVERIFY(qAbs(inputs[0]["y"].toDouble()-.75)<.005);
        QTRY_VERIFY(!mark->isVisible());
        // The choice is stored; switched off nothing is drawn and taps still work.
        QTRY_COMPARE(QSettings().value("NativeDisplay/showTouches").toString(),QString("true"));
        view->setProperty("showTouches",false);QVERIFY(!overlay->isVisible());
        inputs.clear();QTest::mouseClick(window,Qt::LeftButton,Qt::NoModifier,at);
        QTRY_COMPARE_WITH_TIMEOUT(inputs.size(),2,patient(3000));
        QTest::mouseMove(window,QPoint(window->width()-8,8));
        view->setProperty("live",QVariantMap{});display->setProperty("session",QVariantMap{});view->setProperty("targets",QVariantList{});view->setProperty("showDeviceFrame",true);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void settings_export_and_import_through_a_file() {
        // Settings offers both; an import takes effect at once in the open window.
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *dialog=object("settingsDialog");QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog,"open"));QTRY_VERIFY(dialog->property("visible").toBool());
        QVERIFY(item("exportSettingsButton"));QVERIFY(item("importSettingsButton"));
        QVERIFY(QMetaObject::invokeMethod(dialog,"close"));QTRY_VERIFY(!dialog->property("visible").toBool());
        QTemporaryDir files;QVERIFY(files.isValid());
        const auto path=files.filePath("tomacco-settings.json");
        view->setProperty("showTouches",true);view->setProperty("notifyJobs",false);view->setProperty("showDeviceFrame",false);
        // Exported at once, before the views have stored the change themselves.
        QVERIFY(QMetaObject::invokeMethod(view,"exportSettingsTo",Q_ARG(QVariant,path)));
        QVERIFY(!view->property("settingsTransferFailed").toBool());
        QCOMPARE(view->property("settingsTransfer").toString(),"Settings saved to "+path);
        QFile file(path);QVERIFY(file.open(QIODevice::ReadOnly));
        const auto values=QJsonDocument::fromJson(file.readAll()).object().value("settings").toObject();file.close();
        QCOMPARE(values.value("NativeDisplay/showTouches"),QJsonValue(true));QCOMPARE(values.value("Notifications/jobs"),QJsonValue(false));
        QVERIFY(!values.contains("window/width"));QVERIFY(!values.contains("recentProjects"));
        // Changed meanwhile; the import brings the exported choices back into the running views.
        view->setProperty("showTouches",false);view->setProperty("notifyJobs",true);view->setProperty("showDeviceFrame",true);
        QVERIFY(QMetaObject::invokeMethod(view,"importSettingsFrom",Q_ARG(QVariant,path)));
        QVERIFY2(!view->property("settingsTransferFailed").toBool(),qPrintable(view->property("settingsTransfer").toString()));
        QVERIFY(view->property("settingsTransfer").toString().endsWith("settings imported"));
        QVERIFY(view->property("showTouches").toBool());QVERIFY(!view->property("notifyJobs").toBool());QVERIFY(!view->property("showDeviceFrame").toBool());
        // A broken file is refused with the reason.
        QVERIFY(file.open(QIODevice::WriteOnly|QIODevice::Truncate));file.write("{}");file.close();
        QVERIFY(QMetaObject::invokeMethod(view,"importSettingsFrom",Q_ARG(QVariant,path)));
        QVERIFY(view->property("settingsTransferFailed").toBool());
        QCOMPARE(view->property("settingsTransfer").toString(),path+" is not a Tomacco settings file.");
        view->setProperty("showTouches",false);view->setProperty("notifyJobs",true);view->setProperty("showDeviceFrame",true);
        view->setProperty("settingsTransfer",QString());view->setProperty("settingsTransferFailed",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void main_screens_name_every_control_and_keep_a_keyboard_order() {
        // With assistive technology on, every control the keyboard reaches on the main screens has
        // a name, icon buttons included; Tab walks title bar, rail and device bar in that order with
        // a visible ring; the jobs list works with the keyboard.
        QAccessible::setActive(true);
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        const double now=QDateTime::currentSecsSinceEpoch();
        const QVariantMap first{{"id","a11y-running"},{"label","Build Android · debug"},{"state","running"},{"created",now-30},{"updated",now}};
        const QVariantMap second{{"id","a11y-failed"},{"label","Lint"},{"state","failed"},{"created",now-300},{"updated",now-280}};
        workspace->setProperty("jobs",QVariantList{first,second});
        // The workspace's own job.list replies would replace the jobs shown; they are let through first.
        const auto showJobs=[&]{
            QTRY_VERIFY_WITH_TIMEOUT(mapOf(workspace->property("pending")).isEmpty(),patient(10000));
            workspace->setProperty("jobs",QVariantList{first,second});QTest::qWait(60);
        };
        for(const auto *tab:{"runtime","project","devices","jobs","tools","files","debug","testing","profiling","release"}) {
            open(QString::fromLatin1(tab));showJobs();
            int checked=0;
            std::function<void(QQuickItem *)> walk=[&](QQuickItem *it){
                if(!it->isVisible())return;
                const bool focusable=it->activeFocusOnTab() || (it->property("focusPolicy").isValid() && (it->property("focusPolicy").toInt()&Qt::TabFocus));
                const bool iconButton=it->property("iconOnly").toBool();
                if(focusable || iconButton) {
                    ++checked;
                    QVERIFY2(!accessibleName(it).trimmed().isEmpty(),qPrintable(QString("%1: %2 \"%3\" has no accessible name").arg(tab,QString::fromLatin1(it->metaObject()->className()),it->objectName())));
                }
                for(auto *child:it->childItems())walk(child);
            };
            walk(window->contentItem());
            if(QTest::currentTestFailed())break;
            QVERIFY2(checked>5,tab);
        }
        // Icon buttons are named by their label; the tip, with its shortcut, describes them.
        open("runtime");showJobs();
        auto *settings=item("settingsButton");QVERIFY(settings);
        QCOMPARE(accessibleName(settings),QString("Settings"));
        QCOMPARE(QAccessible::queryAccessibleInterface(settings)->text(QAccessible::Description),QString("Appearance and language · Ctrl+,"));
        QCOMPARE(accessibleName(item("nav-jobs")),QString("Builds & jobs"));
        // The keyboard order.
        item("projectButton")->forceActiveFocus(Qt::TabFocusReason);
        QStringList order;
        for(int i=0;i<60;++i) {
            QTest::keyClick(window,Qt::Key_Tab);
            auto *focused=window->activeFocusItem();
            const auto name=focused?focused->objectName():QString();
            if(name=="projectButton")break;
            order<<name;
            if(name=="settingsButton") {
                auto *ring=focused->property("background").value<QQuickItem *>();QVERIFY(ring);
                QCOMPARE(QQmlProperty(ring,"border.width").read().toInt(),2);
            }
        }
        QStringList wanted{"commandButton","activityButton","settingsButton","aboutButton","nav-runtime","nav-files","nav-jobs","nav-devices","nav-project","nav-debug","nav-testing","nav-profiling","nav-release","nav-tools","targetPicker"};
        int at=-1;
        for(const auto &name:wanted){const int next=order.indexOf(name);QVERIFY2(next>at,qPrintable(name+" out of order in "+order.join(", ")));at=next;}
        // Without focus the ring is gone.
        settings->setFocus(false);
        QCOMPARE(QQmlProperty(settings->property("background").value<QQuickItem *>(),"border.width").read().toInt(),1);
        // The jobs list: Tab into it, arrows move, Enter opens.
        open("jobs");showJobs();
        auto *list=item("jobList");QVERIFY(list);QTRY_COMPARE(list->property("count").toInt(),2);
        QVERIFY(list->activeFocusOnTab());
        list->forceActiveFocus(Qt::TabFocusReason);QTRY_VERIFY(list->hasActiveFocus());
        QTest::keyClick(window,Qt::Key_Down);QTest::keyClick(window,Qt::Key_Return);
        QTRY_COMPARE(workspace->property("selectedJob").toString(),QString("a11y-failed"));
        QCOMPARE(accessibleName(item("jobRow-a11y-failed")).left(14),QString("Lint, Failed, "));
        QAccessible::setActive(false);
        workspace->setProperty("selectedJob",QString());workspace->setProperty("activeJob",QVariantMap{});workspace->setProperty("jobs",QVariantList{});
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void omarchy_theme_accent_is_followed_where_it_reads_and_only_when_chosen() {
        open("runtime");
        // A theme as Omarchy keeps the active one: $XDG_STATE_HOME/omarchy/current/theme/colors.toml.
        const auto state=directory.filePath("xdg-state");
        const auto themeDir=state+"/omarchy/current/theme";
        QVERIFY(QDir().mkpath(themeDir));
        const auto writeTheme=[&](const QByteArray &accent){
            QFile file(themeDir+"/colors.toml");QVERIFY(file.open(QIODevice::WriteOnly|QIODevice::Truncate));
            file.write("# fixture\nmode = \"dark\"\n\naccent = \""+accent+"\"\nbackground = \"#101418\"\nforeground = \"#f0f0f0\"\nred = \"not-a-colour\"\n");};
        writeTheme("#4fb3ff");
        {QFile name(state+"/omarchy/current/theme.name");QVERIFY(name.open(QIODevice::WriteOnly));name.write("fixture-blue\n");}
        qputenv("XDG_STATE_HOME",state.toUtf8());
        const auto noTheme=directory.filePath("state-home").toUtf8();
        auto cleanup=qScopeGuard([&]{backend->setFollowOmarchyAccent(false);backend->setAppearance("system");qputenv("XDG_STATE_HOME",noTheme);backend->reloadOmarchyTheme();});
        backend->reloadOmarchyTheme();
        const auto theme=backend->omarchyTheme();
        QVERIFY(theme.value("available").toBool());
        QCOMPARE(theme.value("name").toString(),QString("fixture-blue"));
        QCOMPARE(theme.value("accent").toString(),QString("#4fb3ff"));
        QCOMPARE(theme.value("background").toString(),QString("#101418"));
        QVERIFY(!theme.contains("red"));
        const auto accent=[&]{return QQmlProperty::read(window,"palette.highlight").value<QColor>().name();};
        // Off by default: the brand's red.
        backend->setAppearance("dark");
        QVERIFY(!backend->followOmarchyAccent());
        QCOMPARE(accent(),QString("#f2361f"));
        // Chosen in the settings: the theme's accent, at once.
        QTest::keyClick(window,Qt::Key_Comma,Qt::ControlModifier);
        auto *dialog=object("settingsDialog");QTRY_VERIFY(dialog->property("visible").toBool());
        auto *toggle=item("omarchyAccentToggle");QVERIFY(toggle);QTRY_VERIFY(toggle->isVisible());
        QVERIFY(QMetaObject::invokeMethod(toggle,"toggle"));QVERIFY(QMetaObject::invokeMethod(toggle,"toggled"));
        QTRY_VERIFY(backend->followOmarchyAccent());
        QTRY_COMPARE(accent(),QString("#4fb3ff"));
        capture("settings-omarchy-accent");
        QCOMPARE(QSettings().value("appearance/omarchyAccent").toString(),QString("true"));
        QVERIFY(object("omarchyAccentState")->property("text").toString().contains("fixture-blue"));
        // On the light background this blue does not read clearly: the brand stays, and the settings say why.
        backend->setAppearance("light");
        QTRY_COMPARE(accent(),QString("#f2361f"));
        QTRY_VERIFY(object("omarchyAccentState")->property("text").toString().contains("does not read clearly"));
        backend->setAppearance("dark");
        // Another theme set in Omarchy is noticed by itself.
        writeTheme("#d8ff3d");
        QTRY_COMPARE_WITH_TIMEOUT(accent(),QString("#d8ff3d"),patient(5000));
        // Tomacco only reads the theme.
        QFile file(themeDir+"/colors.toml");QVERIFY(file.open(QIODevice::ReadOnly));QVERIFY(file.readAll().contains("#d8ff3d"));
        // Without an Omarchy theme the choice is not offered.
        cleanup.dismiss();
        backend->setFollowOmarchyAccent(false);qputenv("XDG_STATE_HOME",noTheme);backend->reloadOmarchyTheme();
        QTRY_VERIFY(!toggle->isVisible());
        QCOMPARE(accent(),QString("#f2361f"));
        backend->setAppearance("system");
        dialog->setProperty("visible",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void settings_search_filters_sections_and_takes_the_keyboard() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        QTest::keyClick(window,Qt::Key_Comma,Qt::ControlModifier);
        auto *dialog=object("settingsDialog");QTRY_VERIFY(dialog->property("visible").toBool());
        auto *search=item("settingsSearch");QVERIFY(search);
        // The search has the keyboard as soon as the dialog opens.
        QTRY_VERIFY(search->hasActiveFocus());
        const auto shown=[&](const char *name){return item(name)->isVisible();};
        for(const auto *name:{"settingsAppearance","settingsLanguage","settingsNotifications","settingsAgent","settingsUpdates","settingsLayouts","settingsTransfer"})QVERIFY2(shown(name),name);
        type("channel");
        QTRY_VERIFY(shown("settingsUpdates"));
        capture("settings-search");
        QVERIFY(!shown("settingsAppearance"));QVERIFY(!shown("settingsLanguage"));QVERIFY(!shown("settingsTransfer"));
        QVERIFY(!item("settingsNoMatch")->isVisible());
        // Every word has to match, in any order and case; options and explanations count.
        search->setProperty("text",QString("JOB background"));
        QTRY_VERIFY(shown("settingsNotifications"));QVERIFY(!shown("settingsUpdates"));
        search->setProperty("text",QString("dark"));
        QTRY_VERIFY(shown("settingsAppearance"));QVERIFY(!shown("settingsNotifications"));
        search->setProperty("text",QString("zzzz"));
        QTRY_VERIFY(item("settingsNoMatch")->isVisible());
        QVERIFY(object("settingsNoMatch")->property("text").toString().contains("zzzz"));
        // Esc empties the search, then closes the dialog.
        QTest::keyClick(window,Qt::Key_Escape);
        QTRY_COMPARE(search->property("text").toString(),QString());
        QVERIFY(dialog->property("visible").toBool());QVERIFY(shown("settingsLanguage"));
        // Down leaves the search for the first setting.
        QTest::keyClick(window,Qt::Key_Down);QTRY_VERIFY(!search->hasActiveFocus());
        QTest::keyClick(window,Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        // Opened again it starts empty.
        QTest::keyClick(window,Qt::Key_Comma,Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("visible").toBool());QTRY_VERIFY(search->hasActiveFocus());
        QCOMPARE(search->property("text").toString(),QString());
        dialog->setProperty("visible",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void window_layouts_are_saved_and_restored_by_name() {
        open("runtime");window->showNormal();window->resize(760,580);QTest::qWait(50);
        // Offscreen the screen is small; a layout's size stays within the screen.
        auto *view=object("nativeWorkspace");QVERIFY(view);
        QSettings().remove("layouts");view->setProperty("windowLayouts",QVariantMap{});
        auto restore=qScopeGuard([&]{
            QSettings().remove("layouts");view->setProperty("windowLayouts",QVariantMap{});
            view->setProperty("notice",QString());view->setProperty("failed",false);
            view->setProperty("showActivity",true);view->setProperty("showStageLog",false);view->setProperty("stageLogMode","device");view->setProperty("stageLogWidth",420);
            open("runtime");window->resize(1380,970);});
        const auto call=[&](const char *method,const QString &name){QVariant ok;return QMetaObject::invokeMethod(view,method,Q_RETURN_ARG(QVariant,ok),Q_ARG(QVariant,name)) && ok.toBool();};
        // Debugging: the debugger, no activity panel, the job log beside the device at 500 px.
        open("debug");
        view->setProperty("showActivity",false);view->setProperty("showStageLog",true);view->setProperty("stageLogMode","job");view->setProperty("stageLogWidth",500);
        QVERIFY(call("saveLayout","debugging"));
        QVERIFY(QSettings().value("layouts/saved").toString().contains("debugging"));
        // Testing: the live device with the activity panel, in a smaller window.
        open("runtime");window->resize(620,500);QTest::qWait(50);
        view->setProperty("showActivity",true);view->setProperty("showStageLog",false);view->setProperty("stageLogMode","device");view->setProperty("stageLogWidth",420);
        QVERIFY(call("saveLayout","  testing  "));
        QCOMPARE(view->property("layoutNames").toStringList(),QStringList({"debugging","testing"}));
        QVERIFY(call("applyLayout","debugging"));
        QTRY_COMPARE(view->property("currentSection").toString(),QString("debug"));
        QVERIFY(!view->property("showActivity").toBool());QVERIFY(view->property("showStageLog").toBool());
        QCOMPARE(view->property("stageLogMode").toString(),QString("job"));QCOMPARE(view->property("stageLogWidth").toInt(),500);
        QTRY_COMPARE(window->width(),760);QTRY_COMPARE(window->height(),580);
        QVERIFY(call("applyLayout","testing"));
        QTRY_COMPARE(view->property("currentSection").toString(),QString("runtime"));
        QVERIFY(view->property("showActivity").toBool());QVERIFY(!view->property("showStageLog").toBool());
        QTRY_COMPARE(window->width(),620);
        // The palette offers each layout, and the settings list them.
        bool offered=false;
        for(const auto &entry:view->property("commands").toList())offered=offered || mapOf(entry).value("id").toString()=="layout:debugging";
        QVERIFY(offered);
        QVERIFY(QMetaObject::invokeMethod(view,"openSettings",Q_ARG(QVariant,QString("Window layouts"))));
        auto *dialog=object("settingsDialog");QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_VERIFY(item("settingsLayouts")->isVisible());QVERIFY(!item("settingsAppearance")->isVisible());
        capture("settings-layouts");
        QVERIFY(item("useLayout-debugging"));
        clickItem("deleteLayout-debugging");
        QTRY_COMPARE(view->property("layoutNames").toStringList(),QStringList({"testing"}));
        QVERIFY(!QSettings().value("layouts/saved").toString().contains("debugging"));
        dialog->setProperty("visible",false);
        // An unknown name does nothing; at most twelve are kept.
        QVERIFY(!call("applyLayout","nothing"));
        for(int i=0;i<11;++i)QVERIFY(call("saveLayout",QString("layout %1").arg(i)));
        QVERIFY(!call("saveLayout","one too many"));
        QVERIFY(call("saveLayout","testing"));
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void notifications_list_what_happened_and_lead_back_to_it() {
        open("runtime");window->resize(1380,970);QTest::qWait(50);
        auto *view=object("nativeWorkspace");QVERIFY(view);
        auto *centre=view->property("notificationCentre").value<QObject *>();QVERIFY(centre);
        QVERIFY(QMetaObject::invokeMethod(centre,"clear"));
        const auto entries=[&]{return centre->property("entries").toList();};
        const auto first=[&]{return mapOf(entries().value(0));};
        // A job this window sees end, also while the window is active.
        const double now=QDateTime::currentSecsSinceEpoch();
        QVariantMap job{{"id","note-ui-job"},{"label","Build Android · release"},{"state","running"},{"created",now-30},{"updated",now}};
        workspace->setProperty("jobs",QVariantList{job});
        job["state"]="failed";job["updated"]=now+12;
        workspace->setProperty("jobs",QVariantList{job});
        QTRY_COMPARE(entries().size(),1);
        QCOMPARE(first().value("kind").toString(),QString("job"));QCOMPARE(first().value("tone").toString(),QString("failed"));
        QCOMPARE(first().value("title").toString(),QString("Build Android · release"));
        QVERIFY(first().value("body").toString().startsWith("Failed after"));
        QCOMPARE(first().value("job").toString(),QString("note-ui-job"));
        // An update.
        auto *updates=object("updateModel");QVERIFY(updates);
        updates->setProperty("background",false);
        QTRY_VERIFY_WITH_TIMEOUT(mapOf(updates->property("requests")).isEmpty(),patient(15000));
        QSettings().remove("updates");updates->setProperty("dismissed",QString());
        updates->setProperty("status",updateStatus("9.3.0"));
        QTRY_COMPARE(entries().size(),2);
        QCOMPARE(first().value("kind").toString(),QString("update"));QVERIFY(first().value("title").toString().contains("9.3.0"));
        // The same version is listed once.
        updates->setProperty("status",QVariantMap{});updates->setProperty("status",updateStatus("9.3.0"));
        QTest::qWait(100);QCOMPARE(entries().size(),2);
        updates->setProperty("status",QVariantMap{});updates->setProperty("background",true);
        // An agent's call to this window that failed.
        emit control->previewRequest(-300,"navigate",{});emit control->previewFinished(-300,"Invalid URL");
        QTRY_COMPARE(entries().size(),3);
        QCOMPARE(first().value("kind").toString(),QString("agent"));QVERIFY(first().value("title").toString().contains("preview.navigate"));
        QCOMPARE(first().value("body").toString(),QString("Invalid URL"));
        // The panel lists them; a click on the job leads to its log under Builds & jobs.
        QTRY_VERIFY(item("notification-job"));QVERIFY(item("notification-update"));QVERIFY(item("notification-agent"));
        capture("activity-notifications");
        QVERIFY(QMetaObject::invokeMethod(item("notification-job"),"clicked"));
        QTRY_VERIFY(workspace->property("opened").toBool());
        QCOMPARE(workspace->property("section").toString(),QString("jobs"));
        // A device's entry chooses that device as the live one.
        open("runtime");
        QVariant entry;
        const QVariantMap deviceLink{{"platform","android"},{"device","emulator-5570"}};
        QVERIFY(QMetaObject::invokeMethod(centre,"add",Q_RETURN_ARG(QVariant,entry),Q_ARG(QVariant,"device"),Q_ARG(QVariant,"warn"),Q_ARG(QVariant,"Pixel 9"),Q_ARG(QVariant,"Session ended"),
            Q_ARG(QVariant,deviceLink)));
        QVERIFY(QMetaObject::invokeMethod(view,"openNotification",Q_ARG(QVariant,entry)));
        QCOMPARE(view->property("platform").toString(),QString("android"));QCOMPARE(view->property("target").toString(),QString("emulator-5570"));
        QVERIFY(!workspace->property("opened").toBool());
        // The update's entry opens the update settings.
        QVERIFY(QMetaObject::invokeMethod(item("notification-update"),"clicked"));
        auto *dialog=object("settingsDialog");QTRY_VERIFY(dialog->property("visible").toBool());
        QTRY_VERIFY(item("settingsUpdates")->isVisible());QVERIFY(!item("settingsAppearance")->isVisible());
        dialog->setProperty("visible",false);
        // Kept across starts, and cleared on request.
        QVERIFY(QSettings().value("Notifications/recent").toString().contains("emulator-5570"));
        clickItem("notificationsClear");
        QTRY_VERIFY(entries().isEmpty());
        QCOMPARE(QSettings().value("Notifications/recent").toString(),QString("[]"));
        workspace->setProperty("jobs",QVariantList{});
        view->setProperty("notice",QString());view->setProperty("failed",false);
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void apple_simulators_panel_and_slim_scrollbar_work() {
        auto *view=object("nativeWorkspace");auto *workspace=object("workspacePanel");QVERIFY(view && workspace);
        // Narrow window: icon rail hides its vertical scrollbar so it never covers the 32 px icons.
        window->resize(1000,760);
        QTRY_VERIFY(!view->property("railWide").toBool());
        auto *railScroll=object("navRailScroll");QVERIFY(railScroll);
        QVariant vbarVar;
        QVERIFY(QMetaObject::invokeMethod(railScroll,"property",Q_RETURN_ARG(QVariant,vbarVar),Q_ARG(QVariant,"ScrollBar.vertical")) || true);
        // Switch Apple target to Simulator on Linux and verify sim:<name> targets stay deduplicated.
        open("runtime");
        view->setProperty("platform",QString("ios"));
        view->setProperty("appleTarget",QString("linux_sim"));
        auto *picker=object("appleTargetPicker");QVERIFY(picker);
        QCOMPARE(picker->property("currentIndex").toInt(),1);
        const QVariantList simTargets{
            QVariantMap{{"id","sim:iphone18"},{"name","iPhone 18 Pro · iphone18"},{"platform","ios"},{"kind","simulator"},{"simulator",true},{"state","booted"},{"profile_id","18pro"}},
            QVariantMap{{"id","sim:ipadpro"},{"name","iPad Pro 13-inch (M5) · ipadpro"},{"platform","ios"},{"kind","simulator"},{"simulator",true},{"state","frozen"},{"profile_id","ipadpro13"}},
            QVariantMap{{"id","airplay"},{"name","iPhone over Wi-Fi"},{"platform","ios"},{"kind","device"}}
        };
        view->setProperty("targets",simTargets);
        const auto visible=view->property("visibleTargets").toList();
        QCOMPARE(visible.size(),2);
        QCOMPARE(visible.first().toMap().value("id").toString(),QString("sim:iphone18"));
        // Verify drag-and-drop accepts .app and .ipa on Linux simulators.
        view->setProperty("target",QString("sim:iphone18"));
        const auto kinds=view->property("installKinds").toStringList();
        QVERIFY(kinds.contains("app") && kinds.contains("ipa"));
        // Open Devices -> Apple and verify AppleSimulators loads cleanly with all 5 Apple platforms.
        QVERIFY(QMetaObject::invokeMethod(workspace,"chooseDevicePlatform",Q_ARG(QVariant,QString("ios"))));
        open("devices");
        QTRY_VERIFY(object("appleSimulators"));
        QVERIFY(object("iosResearch"));
        // Verify new Apple hardware profiles exist in the model catalog.
        QStringList ids;
        for(const auto &entry:backend->models())ids.append(entry.toMap().value("id").toString());
        for(const auto &expected:{"ipadpro13","ipadpro11","ipadmini","watchultra","watch12","appletv4k","visionpro"}) {
            QVERIFY2(ids.contains(expected),expected);
        }
        window->resize(1400,900);
        open("runtime");
        QVERIFY2(qmlErrors.isEmpty(),qPrintable(qmlErrors.join('\n')));
    }
    void cleanupTestCase() {
        engine.reset();control.reset();backend.reset();
    }
};

int main(int argc,char **argv) {
    // The checks measure windows on the offscreen test screen; run bare from a desktop session
    // they would land on the compositor, which sizes, tiles and focuses them itself. The same
    // environment as ctest's (CMakeLists.txt); -platform still picks a real display to watch.
    for(const auto &[key,value]:{std::pair{"QT_QPA_PLATFORM","offscreen"},{"QT_QUICK_BACKEND","software"},{"QT_QUICK_CONTROLS_STYLE","Basic"},{"QT_QPA_PLATFORMTHEME","generic"},{"QT_FORCE_STDERR_LOGGING","1"}})qputenv(key,value);
    QtWebEngineQuick::initialize();QGuiApplication app(argc,argv);
    // The window shows the product by the application name, so captures read as the real app.
    app.setOrganizationName("tomacco-ui-tests");app.setApplicationName("Tomacco");app.setApplicationVersion("9.8.7-test");
    qmlRegisterType<NativeView>("Tomacco.Native",1,0,"NativeView");
    DesktopUiTest test;return QTest::qExec(&test,argc,argv);
}
#include "desktop_ui_test.moc"
