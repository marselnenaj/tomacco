import QtQuick
import QtQuick.Window
import QtQuick.Controls
import QtQuick.Layouts
import QtCore
import "."

// A frameless, device-shaped companion window. The live display item is
// reparented into `host`; no second video stream or frame copy is created.
Window {
    id: win
    objectName: "deviceWindow"
    // The controls follow a right-to-left interface; the device picture inside never mirrors.
    LayoutMirroring.enabled: Studio.rightToLeft
    LayoutMirroring.childrenInherit: true
    property real deviceWidth: 320
    property real deviceHeight: 640
    property real zoom: 1
    // Largest zoom offered at all. A live picture sets it to its panel's
    // pixels per point, so the device can be shown pixel for pixel.
    property real maxZoom: 1.5
    property bool showBack: false
    property bool showRotate: false
    property bool showHome: true
    property bool showPower: false
    // The device's back: offered where its profile describes one.
    property bool showFlip: false
    property bool flipped: false
    property bool controlsEnabled: true
    property bool forwardHardwareKeys: false
    // Kept above other windows; offered on the rail where showPin is set.
    // Qt's hint covers X11; Wayland has no such request, so under Hyprland the
    // backend floats and pins the window once the compositor has mapped it.
    property bool stayOnTop: false
    property bool showPin: false
    onStayOnTopChanged: pinTimer.restart()
    Timer {id:pinTimer;interval:250;onTriggered:if(win.visible)Studio.keepOnTop(win,win.stayOnTop)}
    // More rail buttons the device's owner offers, between its own buttons
    // and the zoom: {name, icon, tip}, each answered by extraRequested(name).
    // The names in extraSelected show as switched on.
    property var extraButtons: []
    property var extraSelected: []
    // Keyboard shortcuts the device's owner offers for these buttons, shown
    // in their tooltips; empty where there is none.
    property string homeShortcut: ""
    property string powerShortcut: ""
    property string backShortcut: ""
    // Solo: this window is the whole app, so closing it ends the app instead
    // of returning the device to a workspace that is not on screen.
    property bool solo: false
    // Qt asks every visible window before the app quits. Set while the app
    // itself is quitting so this window does not veto its own shutdown.
    property bool allowClose: false
    property string caption: ""
    // The owner's notice line, shown here as a toast: the main window, where
    // it also appears, is hidden or behind this one while the device floats.
    // A success goes after a few seconds and a failure stays longer; the
    // close button dismisses it for the owner too (noticeDismissed).
    property string notice: ""
    property bool noticeFailed: false
    signal noticeDismissed()
    property bool toastShown: false
    onNoticeChanged: {toastShown=!!notice;if(notice)toastTimer.restart()}
    onNoticeFailedChanged: if(notice)toastTimer.restart()
    Timer {id:toastTimer;interval:win.noticeFailed?12000:4000;onTriggered:if(toastArea.containsMouse)restart();else win.toastShown=false}
    readonly property alias host: deviceHost
    readonly property real pad: Theme.px(12)
    // Largest zoom at which the whole device still fits on the monitor this
    // window is on (not the whole desktop, which spans every monitor).
    readonly property real fitZoom: Math.max(.3,Math.min(maxZoom,(Screen.height-120)/Math.max(1,deviceHeight),(Screen.width-Math.max(160,rail.width+pad*3))/Math.max(1,deviceWidth)))
    onFitZoomChanged: if(visible && zoom>fitZoom)setZoom(fitZoom)
    signal dockRequested()
    signal closeRequested()
    signal homeRequested()
    signal powerRequested()
    signal backRequested()
    signal hardwareKeyRequested(int key, int modifiers, string text)
    signal extraRequested(string name)
    signal rotateRequested()
    signal screenshotRequested()
    // The user chose a zoom (Ctrl+wheel, Ctrl+plus/minus/0 or the rail), as
    // applied. The window's own zooms, the opening zoom and the clamp to the
    // monitor it lands on, do not say so: only a chosen zoom is worth keeping.
    signal zoomChosen(real value)
    // Physical pixels per zoom unit on the monitor this window is on.
    readonly property real pixelRatio: Screen.devicePixelRatio
    // In steps, except the largest zoom: it is the exact pixel ratio on a scaled monitor.
    function setZoom(value) {zoom=Math.max(.3,Math.min(Math.min(maxZoom,fitZoom),Math.abs(value-maxZoom)<.001?value:Math.round(value*20)/20))}
    function chooseZoom(value) {const before=zoom;setZoom(value);if(zoom!==before)zoomChosen(zoom)}
    function move() {startSystemMove()}
    title: caption ? "Tomacco – "+caption : qsTr("Tomacco – Device")
    flags: Qt.Window | Qt.FramelessWindowHint | (stayOnTop ? Qt.WindowStaysOnTopHint : 0)
    // Independent of the main window: Qt would otherwise keep this window
    // hidden for as long as its transient parent is not shown.
    transientParent: null
    color: "transparent"
    // The compositor must not stretch a device: one fixed size per zoom step.
    readonly property int wantedWidth: Math.ceil(deviceWidth*zoom)+pad*3+rail.width
    readonly property int wantedHeight: Math.max(Math.ceil(deviceHeight*zoom),rail.height)+pad*2
    width: wantedWidth; height: wantedHeight
    minimumWidth: wantedWidth; maximumWidth: wantedWidth
    minimumHeight: wantedHeight; maximumHeight: wantedHeight
    onWantedWidthChanged: width=wantedWidth
    onWantedHeightChanged: height=wantedHeight
    onVisibleChanged: {
        if(!visible)return
        if(zoom>fitZoom)setZoom(fitZoom)
        if(stayOnTop)pinTimer.restart()
    }
    // Qt also asks this window while it is hidden, as part of ending the app
    // after the last visible window closed. Only a window on screen answers.
    onClosing: close=>{if(win.allowClose || !win.visible)return;close.accepted=false;if(win.solo)win.closeRequested();else win.dockRequested()}

    // Keys are handled only while this window has focus; an application-wide
    // shortcut would take Escape away from the main window's dialogs. Every
    // other item lives inside this one, so a key the device view does not
    // use itself (it forwards Escape and text to a live device) arrives here.
    Item {
        id: surface
        objectName: "deviceWindowSurface"
        anchors.fill: parent; focus: true
        Keys.onPressed: event=>{
            const control=event.modifiers & Qt.ControlModifier
            if(event.key===Qt.Key_Escape && !win.solo)win.dockRequested()
            else if(control && (event.key===Qt.Key_Plus || event.key===Qt.Key_Equal))win.chooseZoom(win.zoom+.1)
            else if(control && event.key===Qt.Key_Minus)win.chooseZoom(win.zoom-.1)
            else if(control && event.key===Qt.Key_0)win.chooseZoom(Math.min(1,win.fitZoom))
            else if(control && (event.modifiers & Qt.ShiftModifier) && event.key===Qt.Key_S && win.controlsEnabled)win.screenshotRequested()
            else if(win.forwardHardwareKeys) {
                win.hardwareKeyRequested(event.key,event.modifiers,event.text);event.accepted=true;return
            } else return
            event.accepted=true
        }
        // Empty margins and the control rail move the window; the device's own
        // bezel forwards its presses through move().
        MouseArea {anchors.fill:parent;acceptedButtons:Qt.LeftButton;onPressed:win.startSystemMove()}
        Item {
            id: deviceHost
            objectName: "deviceWindowHost"
            x: win.pad; y: Math.round((win.wantedHeight-height)/2)
            width: Math.ceil(win.deviceWidth*win.zoom); height: Math.ceil(win.deviceHeight*win.zoom)
            WheelHandler {
                acceptedModifiers: Qt.ControlModifier
                onWheel: event=>win.chooseZoom(win.zoom+(event.angleDelta.y>0?.05:-.05))
            }
        }
        // Over the lower part of the device, above the home indicator. It
        // takes the clicks on itself only, so the picture around it stays
        // usable; at a small zoom it may reach over the rail and up the
        // window rather than cut an instruction short.
        Rectangle {
            id: toast
            objectName: "deviceWindowNotice"
            z: 3
            visible: win.toastShown && !!win.notice
            width: Math.min(win.width-Theme.gapSm*2,Math.max(deviceHost.width-Theme.gapMd*2,Theme.px(220)),Theme.px(360))
            height: Math.max(toastLabel.implicitHeight+Theme.gapSm*2,toastClose.height+Theme.gapXs*2)
            x: Math.max(Theme.gapSm,Math.min(win.width-Theme.gapSm-width,deviceHost.x+(deviceHost.width-width)/2))
            y: Math.max(Theme.gapSm,deviceHost.y+deviceHost.height-height-Math.max(Theme.gapMd,deviceHost.height*.07))
            radius: Theme.radiusLarge
            color: win.noticeFailed?Theme.dangerSurface:Theme.elevated
            border.color: win.noticeFailed?Theme.danger:Theme.border
            MouseArea {id:toastArea;anchors.fill:parent;hoverEnabled:true;acceptedButtons:Qt.AllButtons}
            // An explicit width, so the wrapped text reports its whole height.
            Text {
                id: toastLabel
                objectName: "deviceWindowNoticeText"
                x: Theme.gapMd; y: Theme.gapSm
                width: toast.width-x-toastClose.width-Theme.gapXs*2
                text: win.notice; color: win.noticeFailed?Theme.danger:Theme.text
                font.pixelSize: Theme.fontSmall; wrapMode: Text.Wrap; maximumLineCount: 24; elide: Text.ElideRight
            }
            StudioButton {id:toastClose;objectName:"deviceWindowNoticeClose";anchors.right:parent.right;anchors.rightMargin:Theme.gapXs;y:Theme.gapXs;iconName:"close";quiet:true;tip:qsTranslate("NativeWorkspace","Dismiss notice");onClicked:{win.toastShown=false;win.noticeDismissed()}}
        }
        Rectangle {
            id: rail
            objectName: "deviceWindowRail"
            x: deviceHost.x+deviceHost.width+win.pad; y: Math.round((win.wantedHeight-height)/2)
            width: Theme.controlHeight+Theme.gapSm*2
            height: Math.min(buttons.implicitHeight+Theme.gapMd,Math.max(Theme.controlHeight+Theme.gapMd,Screen.height-win.pad*2-80))
            radius: Theme.radiusLarge; color: Theme.surface; border.color: Theme.border
            MouseArea {anchors.fill:parent;onPressed:win.startSystemMove()}
            // Enlarged controls stay reachable on a short monitor too. The
            // picture keeps its own zoom; only this control rail scrolls.
            Flickable {
                id:railScroll;objectName:"deviceWindowRailScroll"
                anchors.fill:parent;anchors.margins:Theme.gapSm;anchors.topMargin:Theme.gapMd/2;anchors.bottomMargin:Theme.gapMd/2
                contentWidth:width;contentHeight:buttons.implicitHeight
                clip:true;boundsBehavior:Flickable.StopAtBounds
                ScrollBar.vertical:StudioScrollBar {policy:ScrollBar.AsNeeded}
            ColumnLayout {
                id: buttons
                x:(parent.width-width)/2;spacing:Theme.px(2)
                StudioButton {objectName:"deviceWindowDock";iconName:"close";quiet:true;tip:win.solo?qsTr("Close device window · the device keeps running"):qsTr("Bring back into the workspace");onClicked:{if(win.solo)win.closeRequested();else win.dockRequested()}}
                StudioButton {objectName:"deviceWindowWorkspace";iconName:"project";quiet:true;tip:qsTr("Open in the workspace");visible:win.solo;onClicked:win.dockRequested()}
                Rectangle {Layout.alignment:Qt.AlignHCenter;width:Theme.gapXl;height:1;color:Theme.subtle}
                StudioButton {objectName:"deviceWindowHome";displayText:"";text:"Home";iconName:"home";quiet:true;tip:"Home"+(win.homeShortcut?" · "+win.homeShortcut:"");visible:win.showHome;enabled:win.controlsEnabled;onClicked:win.homeRequested()}
                StudioButton {objectName:"deviceWindowPower";displayText:"";text:qsTr("Side button");iconName:"power";quiet:true;tip:qsTr("Side button · wake or lock the display")+(win.powerShortcut?" · "+win.powerShortcut:"");visible:win.showPower;enabled:win.controlsEnabled;onClicked:win.powerRequested()}
                StudioButton {objectName:"deviceWindowBack";iconName:"back";quiet:true;tip:qsTr("Back")+(win.backShortcut?" · "+win.backShortcut:"");visible:win.showBack;enabled:win.controlsEnabled;onClicked:win.backRequested()}
                StudioButton {objectName:"deviceWindowRotate";iconName:"rotate";quiet:true;tip:qsTr("Rotate");visible:win.showRotate;enabled:win.controlsEnabled;onClicked:win.rotateRequested()}
                StudioButton {objectName:"deviceWindowFlip";iconName:"flip";quiet:true;selected:win.flipped;tip:win.flipped?qsTr("Show the front"):qsTr("Show the back");visible:win.showFlip;onClicked:win.flipped=!win.flipped}
                Repeater {
                    model:win.extraButtons
                    StudioButton {
                        required property var modelData
                        objectName:"deviceWindowExtra_"+modelData.name
                        iconName:modelData.icon;quiet:true;tip:modelData.tip
                        selected:win.extraSelected.indexOf(modelData.name)>=0
                        enabled:win.controlsEnabled
                        onClicked:win.extraRequested(modelData.name)
                    }
                }
                StudioButton {objectName:"deviceWindowPin";iconName:"pin";quiet:true;selected:win.stayOnTop;visible:win.showPin;tip:win.stayOnTop?qsTr("Stop keeping this window above the others"):qsTr("Keep this window above the others");onClicked:win.stayOnTop=!win.stayOnTop}
                StudioButton {iconName:"camera";quiet:true;objectName:"deviceWindowScreenshot";tip:qsTr("Save and copy a screenshot · Ctrl+Shift+S");enabled:win.controlsEnabled;onClicked:win.screenshotRequested()}
                Rectangle {Layout.alignment:Qt.AlignHCenter;width:Theme.gapXl;height:1;color:Theme.subtle}
                StudioButton {objectName:"deviceWindowZoomIn";iconName:"plus";quiet:true;tip:qsTr("Larger · Ctrl+mouse wheel");enabled:win.zoom<Math.min(win.maxZoom,win.fitZoom);onClicked:win.chooseZoom(win.zoom+.1)}
                Text {Layout.alignment:Qt.AlignHCenter;text:Math.round(win.zoom*100)+"%";color:Theme.faint;font.family:Theme.mono;font.pixelSize:Theme.fontMicro}
                StudioButton {objectName:"deviceWindowZoomOut";displayText:"";text:"−";iconName:"minus";quiet:true;tip:qsTr("Smaller · Ctrl+mouse wheel");enabled:win.zoom>.3;onClicked:win.chooseZoom(win.zoom-.1)}
            }
            }
        }
    }
}
