import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "."

// Linux-native Apple simulators (iPhone, iPad, Apple Watch, Apple TV and Apple
// Vision Pro) backed out-of-process by GPL-3.0-or-later x86sim.
Rectangle {
    id: view
    objectName: "appleSimulators"
    required property var workspace
    readonly property bool phone: workspace.phone===true
    implicitHeight: body.implicitHeight + (phone ? Theme.mobileGutter*2 : Theme.gapLg*2)
    radius: phone ? 0 : Theme.radius
    color: Theme.surface
    border.width: phone ? 0 : 1
    border.color: Theme.subtle

    property var status: ({installed:false,ready:false,host:{},devices:[],checks:[]})
    property var devices: []
    property var models: []
    property var runtimes: []
    property var requests: ({})
    property var pendingBoots: ({})
    property string notice: ""
    property bool failed: false
    property bool loadingModels: false
    property bool loadingRuntimes: false
    property bool creating: false
    property bool deleting: false
    property string installJob: ""
    property string fetchJob: ""

    // Create dialog state
    property string createPlatform: "ios"
    property string createQuery: ""
    property var selectedModel: null
    property string selectedRuntime: ""

    // Runtimes dialog filter
    property string runtimePlatform: "all"

    // Manage dialog state
    property var managing: ({})
    property string manageNotice: ""
    property bool manageFailed: false

    readonly property bool installed: status.installed===true
    readonly property bool ready: status.ready===true
    readonly property bool hostSupported: !status.host || status.host.supported!==false
    readonly property string gpuSummary: {
        let h=status.host || ({})
        let t=h.gpu_transport || ""
        if(t==="amd-radv-udmabuf-zero-copy")return qsTr("AMD Vulkan · zero-copy udmabuf")
        if(t==="nvidia-vulkan-external-memory-host")return qsTr("NVIDIA Vulkan · host memory")
        if(t==="intel-anv-vulkan")return qsTr("Intel ANV Vulkan")
        if(t==="cpu-lavapipe")return qsTr("Software Vulkan (Lavapipe)")
        return t
    }
    readonly property var installedRuntimes: runtimes.filter(r=>r.installed===true)
    readonly property var platformModels: {
        let q=createQuery.trim().toLowerCase()
        return models.filter(m=>{
            if(m.platform!==createPlatform)return false
            if(!q)return true
            return (m.name+" "+m.identifier+" "+m.resolution).toLowerCase().indexOf(q)>=0
        })
    }
    readonly property string neededRuntimePlatform: createPlatform==="ipados"?"ios":createPlatform
    readonly property var matchingInstalledRuntimes: runtimes.filter(r=>r.installed===true && r.platform===neededRuntimePlatform)
    readonly property var recommendedRuntime: {
        let candidates=runtimes.filter(r=>r.platform===neededRuntimePlatform && r.name.indexOf("beta")<0 && r.name.indexOf("Release Candidate")<0)
        if(!candidates.length)candidates=runtimes.filter(r=>r.platform===neededRuntimePlatform)
        return candidates.length?candidates[candidates.length-1]:null
    }
    readonly property var filteredRuntimes: {
        let list=runtimes.filter(r=>runtimePlatform==="all" || r.platform===runtimePlatform)
        // Installed first, then newest builds first.
        let inst=list.filter(r=>r.installed===true).reverse()
        let rest=list.filter(r=>r.installed!==true).reverse()
        return inst.concat(rest)
    }

    function familyLabel(family) {
        return ({iphone:"iPhone",ipad:"iPad",watch:"Watch",tv:"Apple TV",vision:"Vision Pro"})[family] || "Apple"
    }
    function stateLabel(dev) {
        if(!dev)return ""
        if(pendingBoots[dev.name])return qsTr("Starting…")
        if(dev.state==="booted")return qsTr("Running")
        if(dev.state==="frozen")return qsTr("Frozen · 0% CPU")
        if(dev.state==="starting")return qsTr("Starting…")
        return qsTr("Off")
    }
    function stateTone(dev) {
        if(!dev)return "idle"
        if(pendingBoots[dev.name] || dev.state==="starting")return "busy"
        if(dev.state==="booted")return "ok"
        if(dev.state==="frozen")return "warn"
        return "idle"
    }
    function stateDot(dev) {
        if(!dev)return Theme.faint
        if(pendingBoots[dev.name] || dev.state==="starting")return Theme.warning
        if(dev.state==="booted")return Theme.success
        if(dev.state==="frozen")return Theme.accentInk
        return Theme.faint
    }
    function deviceSummary(dev) {
        let parts=[]
        if(dev.os)parts.push(dev.os)
        parts.push(stateLabel(dev))
        if(dev.state==="booted") {
            if(dev.memory_mb)parts.push(Math.round(dev.memory_mb)+" MB")
            if(dev.gpu_buffers)parts.push(dev.gpu_buffers)
        }
        return parts.join(" · ")
    }
    function slugifyModel(name) {
        let base=String(name || "iphone").toLowerCase().replace(/[^a-z0-9]+/g,"-").replace(/^-+|-+$/g,"").slice(0,28)
        if(!base)base="sim"
        let candidate=base, n=2
        while(devices.some(d=>d.name===candidate))candidate=base+"-"+(n++)
        return candidate
    }
    function request(op, args, quiet) {
        let sig=JSON.stringify(args || {})
        if(quiet)for(let k in requests)if(requests[k].op===op && requests[k].sig===sig)return Number(k)
        let id=Agent.request(op,args || {})
        requests[id]={op:op,args:args || {},sig:sig,quiet:!!quiet}
        return id
    }
    function refresh() {
        request("ios.sim.status",{},true)
    }
    function openCreateDialog() {
        notice="";failed=false;createQuery="";selectedRuntime=""
        if(!models.length && !loadingModels){loadingModels=true;request("ios.sim.models",{})}
        if(!runtimes.length && !loadingRuntimes){loadingRuntimes=true;request("ios.sim.runtimes",{platform:"all"})}
        selectFirstModel()
        createDialog.open()
    }
    function selectFirstModel() {
        let list=platformModels
        if(list.length) {
            selectedModel=list[0]
            simNameField.text=slugifyModel(list[0].name)
        } else {
            selectedModel=null
        }
    }
    function openRuntimesDialog() {
        notice="";failed=false
        loadingRuntimes=true
        request("ios.sim.runtimes",{platform:"all"})
        runtimesDialog.open()
    }
    function openSimulator(dev) {
        if(!dev)return
        if(dev.state==="booted") {
            workspace.runtimeRequested("ios",dev.id)
            return
        }
        if(dev.state==="frozen") {
            notice=qsTr("Waking %1…").arg(dev.name);failed=false
            request("ios.sim.thaw",{device:dev.id})
            return
        }
        startSimulator(dev,true)
    }
    function startSimulator(dev, openAfter) {
        if(!dev || pendingBoots[dev.name])return
        pendingBoots=Object.assign({},pendingBoots,{[dev.name]:{openAfter:!!openAfter,id:""}})
        notice=qsTr("Starting %1…").arg(dev.name);failed=false
        request("ios.sim.start",{device:dev.id,wait_seconds:120})
    }
    function freezeSimulator(dev) {
        if(!dev)return
        notice=qsTr("Freezing %1 to 0% CPU…").arg(dev.name);failed=false
        request("ios.sim.freeze",{device:dev.id})
    }
    function stopSimulator(dev) {
        if(!dev)return
        notice=qsTr("Stopping %1…").arg(dev.name);failed=false
        request("ios.sim.stop",{device:dev.id})
    }
    function openManage(dev) {
        managing=dev;manageNotice="";manageFailed=false
        cloneNameField.text=dev.name+"-copy"
        savedNameField.text="clean"
        deleteConfirmField.text=""
        manageDialog.open()
    }

    onCreatePlatformChanged: selectFirstModel()
    onVisibleChanged: if(visible)refresh()
    Component.onCompleted: if(visible)refresh()

    Timer {
        interval: 3000; repeat: true
        running: view.visible || Object.keys(view.pendingBoots).length>0 || !!view.installJob || !!view.fetchJob
        onTriggered: {
            view.refresh()
            if(view.installJob)view.request("job.get",{job_id:view.installJob},true)
            if(view.fetchJob)view.request("job.get",{job_id:view.fetchJob},true)
            for(let name in view.pendingBoots)if(view.pendingBoots[name].id)view.request("job.get",{job_id:view.pendingBoots[name].id},true)
        }
    }

    Connections {
        target: Agent
        function onApiFinished(id, op, response) {
            let ctx=view.requests[id];if(!ctx)return;delete view.requests[id]
            if(!response.ok) {
                if(op==="ios.sim.models")view.loadingModels=false
                if(op==="ios.sim.runtimes")view.loadingRuntimes=false
                if(op==="ios.sim.create")view.creating=false
                if(op==="ios.sim.delete")view.deleting=false
                if(op==="ios.sim.start") {
                    let devName=String(ctx.args.device || "").replace(/^sim:/,"")
                    let next=Object.assign({},view.pendingBoots);delete next[devName];view.pendingBoots=next
                }
                if(op==="ios.sim.control" || op==="ios.sim.install_app" || op==="ios.sim.delete") {
                    view.manageNotice=response.error.message;view.manageFailed=true
                }
                if(!ctx.quiet) {
                    view.notice=response.error.message+(response.error.remedy?" · "+response.error.remedy:"")
                    view.failed=true
                }
                return
            }
            let r=response.result
            if(op==="ios.sim.status") {
                view.status=r
                let list=r.devices || []
                if(JSON.stringify(list)!==JSON.stringify(view.devices))view.devices=list
                let next=Object.assign({},view.pendingBoots)
                for(let name in next) {
                    let dev=list.find(d=>d.name===name && d.state==="booted")
                    if(dev) {
                        let openAfter=next[name].openAfter
                        delete next[name]
                        view.notice=qsTr("%1 is ready").arg(dev.name);view.failed=false
                        workspace.request("device.list",{})
                        if(openAfter)workspace.runtimeRequested("ios",dev.id)
                    }
                }
                view.pendingBoots=next
            }
            if(op==="ios.sim.models") {
                view.loadingModels=false
                view.models=r.models || []
                view.selectFirstModel()
            }
            if(op==="ios.sim.runtimes") {
                view.loadingRuntimes=false
                view.runtimes=r.runtimes || []
            }
            if(op==="ios.sim.install" || op==="ios.sim.setup_xcode") {
                if(r.id){view.installJob=r.id;workspace.selectJob(r)}
                view.notice=op==="ios.sim.install"?qsTr("Installing x86sim engine · progress under Builds & jobs"):qsTr("Extracting Xcode simulator support · progress under Builds & jobs")
                view.failed=false
            }
            if(op==="ios.sim.runtime_fetch") {
                if(r.id){view.fetchJob=r.id;workspace.selectJob(r)}
                view.notice=qsTr("Downloading Apple simulator runtime %1 · progress under Builds & jobs").arg(ctx.args.build || "")
                view.failed=false
            }
            if(op==="ios.sim.create") {
                view.creating=false
                createDialog.close()
                view.notice=qsTr("Created simulator %1 (%2)").arg(r.name).arg(r.model)
                view.failed=false
                view.refresh()
                workspace.request("device.list",{})
            }
            if(op==="ios.sim.start") {
                let devName=String(ctx.args.device || "").replace(/^sim:/,"")
                if(r.resumed_from_freeze) {
                    let info=view.pendingBoots[devName]
                    let next=Object.assign({},view.pendingBoots);delete next[devName];view.pendingBoots=next
                    view.notice=qsTr("Woke %1 in %2 ms").arg(devName).arg(r.thaw_ms || 0);view.failed=false
                    view.refresh();workspace.request("device.list",{})
                    if(info && info.openAfter)workspace.runtimeRequested("ios","sim:"+devName)
                } else if(r.id) {
                    let info=view.pendingBoots[devName] || ({openAfter:true})
                    view.pendingBoots=Object.assign({},view.pendingBoots,{[devName]:Object.assign({},info,{id:r.id})})
                    workspace.selectJob(r)
                }
            }
            if(op==="ios.sim.thaw") {
                view.notice=qsTr("Woke %1 in %2 ms").arg(r.name).arg(r.thaw_ms || 0);view.failed=false
                view.refresh();workspace.request("device.list",{})
                workspace.runtimeRequested("ios",r.device)
            }
            if(op==="ios.sim.freeze") {
                view.notice=qsTr("Froze %1 in %2 ms · 0% CPU").arg(r.name).arg(r.freeze_ms || 0);view.failed=false
                view.refresh();workspace.request("device.list",{})
            }
            if(op==="ios.sim.stop") {
                view.notice=qsTr("Stopped %1").arg(r.name);view.failed=false
                view.refresh();workspace.request("device.list",{})
            }
            if(op==="ios.sim.delete") {
                view.deleting=false
                manageDialog.close()
                view.notice=qsTr("Deleted simulator %1").arg(r.name);view.failed=false
                view.refresh();workspace.request("device.list",{})
            }
            if(op==="ios.sim.install_app") {
                view.manageNotice=r.unchanged?qsTr("App already up to date (unchanged)"):qsTr("App installed on %1").arg(r.name)
                view.manageFailed=false
            }
            if(op==="ios.sim.control") {
                let act=r.action || ""
                view.manageNotice=act==="clone"?qsTr("Cloned to %1").arg(r.clone || ""):qsTr("Applied %1").arg(act)
                view.manageFailed=false
                if(act==="clone"){view.refresh();workspace.request("device.list",{})}
            }
            if(op==="job.get") {
                let done=["succeeded","failed","cancelled","timed_out"].indexOf(r.state)>=0
                if(done && r.id===view.installJob) {
                    view.installJob=""
                    view.notice=r.state==="succeeded"?qsTr("Apple simulator setup finished"):qsTr("Setup failed · see Builds & jobs")
                    view.failed=r.state!=="succeeded"
                    view.refresh()
                }
                if(done && r.id===view.fetchJob) {
                    view.fetchJob=""
                    view.notice=r.state==="succeeded"?qsTr("Apple simulator runtime installed"):qsTr("Runtime download failed · see Builds & jobs")
                    view.failed=r.state!=="succeeded"
                    view.refresh()
                    view.request("ios.sim.runtimes",{platform:"all"},true)
                }
                for(let name in view.pendingBoots) {
                    if(view.pendingBoots[name].id===r.id && done) {
                        let openAfter=view.pendingBoots[name].openAfter
                        let next=Object.assign({},view.pendingBoots);delete next[name];view.pendingBoots=next
                        if(r.state==="succeeded") {
                            view.notice=qsTr("%1 is ready").arg(name);view.failed=false
                            view.refresh();workspace.request("device.list",{})
                            if(openAfter)workspace.runtimeRequested("ios","sim:"+name)
                        } else {
                            view.notice=qsTr("Could not start %1 · see Builds & jobs").arg(name);view.failed=true
                        }
                    }
                }
            }
        }
    }

    ColumnLayout {
        id: body
        anchors.fill: parent
        anchors.margins: view.phone ? Theme.mobileGutter : Theme.gapLg
        spacing: Theme.gapMd

        RowLayout {
            Layout.fillWidth: true; spacing: Theme.gapSm
            StudioIcon { name: "devices"; color: Theme.accent }
            ColumnLayout {
                Layout.fillWidth: true; spacing: Theme.gapXxs
                StudioHeading { Layout.fillWidth: true; text: qsTr("Apple Simulators on Linux"); size: Theme.fontTitle }
                Text {
                    Layout.fillWidth: true
                    text: qsTr("iPhone, iPad, Apple Watch, Apple TV and Apple Vision Pro directly on Linux · zero-copy live view and 0% CPU freeze.")
                    color: Theme.muted; font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
                }
            }
            Flow {
                spacing: Theme.gapXs
                StudioButton {
                    objectName: "appleSimNewButton"
                    text: qsTr("New simulator"); iconName: "plus"; accent: true
                    visible: view.installed
                    onClicked: view.openCreateDialog()
                }
                StudioButton {
                    objectName: "appleSimRuntimesButton"
                    text: qsTr("Runtimes"); quiet: true
                    visible: view.installed
                    onClicked: view.openRuntimesDialog()
                }
                StudioButton {
                    objectName: "appleSimSetupXcodeButton"
                    text: qsTr("Import Xcode.xip"); quiet: true
                    visible: view.installed
                    onClicked: xcodePicker.open()
                }
                StudioButton {
                    objectName: "appleSimInstallButton"
                    text: qsTr("Install x86sim"); accent: true
                    visible: !view.installed && view.hostSupported
                    enabled: !view.installJob
                    onClicked: view.request("ios.sim.install",{})
                }
            }
        }

        // Host & readiness status strip
        Flow {
            Layout.fillWidth: true; spacing: Theme.gapMd
            StudioStatus {
                tone: view.ready ? "ok" : view.installed ? "warn" : "idle"
                text: view.ready ? qsTr("Ready · x86sim") : view.installed ? qsTr("Setup incomplete · import Xcode.xip or fetch a runtime") : view.hostSupported ? qsTr("x86sim not installed yet") : qsTr("Requires x86_64 Linux")
            }
            Text {
                visible: !!view.gpuSummary
                text: view.gpuSummary
                color: Theme.faint; font.family: Theme.mono; font.pixelSize: Theme.fontMicro
            }
            Text {
                visible: !!(view.status.host && view.status.host.cgroup_v2)
                text: qsTr("cgroup v2 freeze")
                color: Theme.faint; font.family: Theme.mono; font.pixelSize: Theme.fontMicro
            }
        }

        Text {
            objectName: "appleSimNotice"
            visible: !!view.notice
            Layout.fillWidth: true
            text: view.notice
            color: view.failed ? Theme.danger : Theme.muted
            font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
        }

        // Created simulators list
        ColumnLayout {
            Layout.fillWidth: true; spacing: Theme.gapXs
            visible: view.devices.length>0
            Repeater {
                model: view.devices
                Rectangle {
                    id: simRow
                    required property var modelData
                    objectName: "appleSimRow-"+modelData.name
                    Layout.fillWidth: true
                    implicitHeight: rowContent.implicitHeight + Theme.gapSm*2
                    radius: Theme.radius
                    color: Theme.elevated
                    border.color: modelData.state==="booted" ? Theme.success : Theme.subtle

                    RowLayout {
                        id: rowContent
                        anchors.fill: parent; anchors.margins: Theme.gapSm; spacing: Theme.gapMd
                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: view.stateDot(simRow.modelData)
                        }
                        ColumnLayout {
                            Layout.fillWidth: true; spacing: Theme.gapXxs
                            RowLayout {
                                spacing: Theme.gapXs
                                Text {
                                    text: (simRow.modelData.model || simRow.modelData.name) + " · " + simRow.modelData.name
                                    color: Theme.text; font.pixelSize: Theme.fontBody; font.weight: Font.Medium
                                    elide: Text.ElideRight; Layout.fillWidth: true
                                }
                                Rectangle {
                                    radius: Theme.radiusSmall; color: Theme.surface; border.color: Theme.border
                                    implicitWidth: famLabel.implicitWidth + Theme.gapSm; implicitHeight: famLabel.implicitHeight + 4
                                    Text {
                                        id: famLabel; anchors.centerIn: parent
                                        text: view.familyLabel(simRow.modelData.device_family)
                                        color: Theme.muted; font.family: Theme.mono; font.pixelSize: Theme.fontMicro
                                    }
                                }
                            }
                            Text {
                                Layout.fillWidth: true
                                text: view.deviceSummary(simRow.modelData)
                                color: Theme.faint; font.family: Theme.mono; font.pixelSize: Theme.fontMicro
                                elide: Text.ElideRight
                            }
                        }
                        Flow {
                            spacing: Theme.gapXs
                            StudioButton {
                                objectName: "appleSimOpen-"+simRow.modelData.name
                                text: simRow.modelData.state==="booted" ? qsTr("Open") : simRow.modelData.state==="frozen" ? qsTr("Wake") : qsTr("Start")
                                iconName: simRow.modelData.state==="booted" ? "phone" : "play"
                                accent: simRow.modelData.state==="booted" || simRow.modelData.state==="frozen"
                                enabled: !view.pendingBoots[simRow.modelData.name]
                                onClicked: view.openSimulator(simRow.modelData)
                            }
                            StudioButton {
                                objectName: "appleSimFreeze-"+simRow.modelData.name
                                text: qsTr("Freeze"); iconName: "pause"; quiet: true
                                visible: simRow.modelData.state==="booted"
                                tip: qsTr("Freeze to 0% CPU via Linux cgroup v2 (instant wake)")
                                onClicked: view.freezeSimulator(simRow.modelData)
                            }
                            StudioButton {
                                objectName: "appleSimStop-"+simRow.modelData.name
                                text: qsTr("Stop"); iconName: "stop"; quiet: true
                                visible: simRow.modelData.state==="booted" || simRow.modelData.state==="frozen" || simRow.modelData.state==="starting"
                                onClicked: view.stopSimulator(simRow.modelData)
                            }
                            StudioButton {
                                objectName: "appleSimManage-"+simRow.modelData.name
                                iconName: "settings"; quiet: true; tip: qsTr("Manage simulator")
                                onClicked: view.openManage(simRow.modelData)
                            }
                        }
                    }
                }
            }
        }

        // Empty state when x86sim is installed but no simulator exists yet
        RowLayout {
            Layout.fillWidth: true; spacing: Theme.gapSm
            visible: view.installed && view.devices.length===0
            Text {
                Layout.fillWidth: true
                text: qsTr("No Apple simulator created yet. Create any iPhone, iPad, Apple Watch, Apple TV or Apple Vision Pro model.")
                color: Theme.muted; font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
            }
        }
    }

    // Create Simulator Dialog (all 74 models across 5 Apple platforms)
    StudioDialog {
        id: createDialog
        objectName: "appleSimCreateDialog"
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(parent ? parent.width - Theme.gapXl : 680, Theme.px(680))
        height: Math.min(parent ? parent.height - Theme.gapXl : 620, Theme.px(620))
        modal: true
        title: qsTr("New Apple simulator")

        contentItem: ColumnLayout {
            spacing: Theme.gapSm
            StudioSegmented {
                Layout.fillWidth: true
                current: view.createPlatform
                model: [
                    {id:"ios", label:"iPhone", objectName:"appleSimCat-ios"},
                    {id:"ipados", label:"iPad", objectName:"appleSimCat-ipados"},
                    {id:"watchos", label:"Watch", objectName:"appleSimCat-watchos"},
                    {id:"tvos", label:"TV", objectName:"appleSimCat-tvos"},
                    {id:"visionos", label:"Vision", objectName:"appleSimCat-visionos"}
                ]
                onChosen: id => { view.createPlatform = id }
            }
            StudioTextField {
                id: modelSearch
                Layout.fillWidth: true
                placeholderText: qsTr("Filter models (e.g. iPhone 18 Pro, iPad Pro, Ultra, Vision)…")
                text: view.createQuery
                onTextEdited: { view.createQuery = text; view.selectFirstModel() }
            }
            ListView {
                id: modelList
                objectName: "appleSimModelList"
                Layout.fillWidth: true; Layout.fillHeight: true; clip: true
                spacing: 2
                model: view.platformModels
                delegate: ItemDelegate {
                    id: mRow
                    required property var modelData
                    readonly property bool picked: !!view.selectedModel && view.selectedModel.name===modelData.name && view.selectedModel.identifier===modelData.identifier
                    width: ListView.view.width; height: Theme.rowHeight + Theme.gapXs
                    background: Rectangle {
                        radius: Theme.radiusSmall
                        color: mRow.picked ? Theme.selected : mRow.hovered ? Theme.hover : "transparent"
                        border.color: mRow.picked ? Theme.accentInk : "transparent"
                    }
                    contentItem: RowLayout {
                        spacing: Theme.gapSm
                        Text {
                            Layout.fillWidth: true
                            text: mRow.modelData.name
                            color: mRow.picked ? Theme.text : Theme.muted
                            font.pixelSize: Theme.fontBody; font.weight: mRow.picked ? Font.Medium : Font.Normal
                            elide: Text.ElideRight
                        }
                        Text {
                            text: mRow.modelData.resolution + " · @" + mRow.modelData.scale + "x"
                            color: Theme.faint; font.family: Theme.mono; font.pixelSize: Theme.fontMicro
                        }
                    }
                    onClicked: {
                        view.selectedModel = modelData
                        simNameField.text = view.slugifyModel(modelData.name)
                    }
                }
                ScrollBar.vertical: StudioScrollBar {}
                Text {
                    anchors.centerIn: parent
                    visible: modelList.count===0
                    text: view.loadingModels ? qsTr("Loading Apple device models…") : qsTr("No matching model")
                    color: Theme.muted; font.pixelSize: Theme.fontSmall
                }
            }
            // Runtime readiness notice for the chosen platform (watchOS / tvOS / visionOS / iOS)
            Rectangle {
                Layout.fillWidth: true
                visible: view.runtimes.length>0 && view.matchingInstalledRuntimes.length===0
                implicitHeight: rtWarnRow.implicitHeight + Theme.gapSm*2
                radius: Theme.radiusSmall; color: Theme.warningSurface; border.color: Theme.warning
                RowLayout {
                    id: rtWarnRow; anchors.fill: parent; anchors.margins: Theme.gapSm; spacing: Theme.gapSm
                    Text {
                        Layout.fillWidth: true
                        text: view.recommendedRuntime
                            ? qsTr("No %1 runtime installed yet (%2 · %3).").arg(view.neededRuntimePlatform).arg(view.recommendedRuntime.name).arg(view.recommendedRuntime.size)
                            : qsTr("No %1 runtime installed yet. Download one under Runtimes first.").arg(view.neededRuntimePlatform)
                        color: Theme.text; font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
                    }
                    StudioButton {
                        visible: !!view.recommendedRuntime
                        text: qsTr("Download runtime")
                        enabled: !view.fetchJob
                        onClicked: view.request("ios.sim.runtime_fetch",{build:view.recommendedRuntime.build})
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true; spacing: Theme.gapSm
                ColumnLayout {
                    Layout.fillWidth: true; spacing: Theme.gapXxs
                    StudioSection { text: qsTr("Simulator name") }
                    StudioTextField {
                        id: simNameField; objectName: "appleSimNameField"
                        Layout.fillWidth: true
                        placeholderText: "iphone-18-pro"
                        font.family: Theme.mono
                    }
                }
                StudioButton {
                    objectName: "appleSimCreateSubmit"
                    Layout.alignment: Qt.AlignBottom
                    text: view.creating ? qsTr("Creating…") : qsTr("Create simulator")
                    iconName: "plus"; accent: true
                    enabled: !view.creating && !!view.selectedModel && simNameField.text.trim().length>0
                    onClicked: {
                        view.creating=true
                        let args={name:simNameField.text.trim(), model:view.selectedModel.name}
                        if(view.selectedRuntime)args.runtime=view.selectedRuntime
                        view.request("ios.sim.create",args)
                    }
                }
            }
        }
        standardButtons: Dialog.Cancel
    }

    // Official Apple Simulator Runtimes Dialog
    StudioDialog {
        id: runtimesDialog
        objectName: "appleSimRuntimesDialog"
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(parent ? parent.width - Theme.gapXl : 680, Theme.px(680))
        height: Math.min(parent ? parent.height - Theme.gapXl : 560, Theme.px(560))
        modal: true
        title: qsTr("Apple simulator runtimes")

        contentItem: ColumnLayout {
            spacing: Theme.gapSm
            Text {
                Layout.fillWidth: true
                text: qsTr("Official Apple simulator runtimes are downloaded directly to your user directory. Nothing is shipped with Tomacco.")
                color: Theme.muted; font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
            }
            StudioSegmented {
                Layout.fillWidth: true
                current: view.runtimePlatform
                model: [
                    {id:"all", label:qsTr("All")},
                    {id:"ios", label:"iOS / iPadOS"},
                    {id:"watchos", label:"watchOS"},
                    {id:"tvos", label:"tvOS"},
                    {id:"visionos", label:"visionOS"}
                ]
                onChosen: id => { view.runtimePlatform = id }
            }
            ListView {
                Layout.fillWidth: true; Layout.fillHeight: true; clip: true; spacing: Theme.gapXs
                model: view.filteredRuntimes
                delegate: Rectangle {
                    id: rtRow
                    required property var modelData
                    width: ListView.view.width; height: Theme.rowHeight + Theme.gapMd
                    radius: Theme.radiusSmall; color: Theme.elevated
                    border.color: modelData.installed ? Theme.success : Theme.subtle
                    RowLayout {
                        anchors.fill: parent; anchors.leftMargin: Theme.gapSm; anchors.rightMargin: Theme.gapSm; spacing: Theme.gapSm
                        ColumnLayout {
                            Layout.fillWidth: true; spacing: 2
                            Text { Layout.fillWidth: true; text: rtRow.modelData.name; color: Theme.text; font.pixelSize: Theme.fontBody; elide: Text.ElideRight }
                            Text { Layout.fillWidth: true; text: rtRow.modelData.build + " · " + rtRow.modelData.size; color: Theme.faint; font.family: Theme.mono; font.pixelSize: Theme.fontMicro }
                        }
                        StudioStatus { visible: rtRow.modelData.installed===true; tone: "ok"; text: qsTr("Installed") }
                        StudioButton {
                            visible: rtRow.modelData.installed!==true
                            text: qsTr("Download"); quiet: true
                            enabled: !view.fetchJob
                            onClicked: view.request("ios.sim.runtime_fetch",{build:rtRow.modelData.build})
                        }
                    }
                }
                ScrollBar.vertical: StudioScrollBar {}
                Text {
                    anchors.centerIn: parent
                    visible: view.filteredRuntimes.length===0
                    text: view.loadingRuntimes ? qsTr("Loading available runtimes…") : qsTr("No runtimes listed")
                    color: Theme.muted; font.pixelSize: Theme.fontSmall
                }
            }
        }
        standardButtons: Dialog.Close
    }

    // Manage Simulator Dialog (appearance, status bar, fidelity, install app, clone, snapshot, delete)
    StudioDialog {
        id: manageDialog
        objectName: "appleSimManageDialog"
        parent: Overlay.overlay
        anchors.centerIn: parent
        width: Math.min(parent ? parent.width - Theme.gapXl : 560, Theme.px(560))
        modal: true
        title: (view.managing.model || view.managing.name || qsTr("Simulator")) + (view.managing.name ? " · " + view.managing.name : "")

        contentItem: StudioScrollView {
            clip: true; contentWidth: availableWidth
            ColumnLayout {
                width: parent.width - Theme.gapSm; spacing: Theme.gapMd
                Text {
                    visible: !!view.manageNotice
                    Layout.fillWidth: true; text: view.manageNotice
                    color: view.manageFailed ? Theme.danger : Theme.success
                    font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
                }
                ColumnLayout {
                    Layout.fillWidth: true; spacing: Theme.gapXs
                    StudioSection { text: qsTr("Appearance & status bar") }
                    Flow {
                        Layout.fillWidth: true; spacing: Theme.gapXs
                        StudioButton { text: qsTr("Light"); iconName: "sun"; quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"ui",setting:"appearance",value:"light"}) }
                        StudioButton { text: qsTr("Dark"); iconName: "moon"; quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"ui",setting:"appearance",value:"dark"}) }
                        StudioButton { text: qsTr("Clean 9:41 bar"); quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"status_bar",time:"9:41",battery_level:"100"}) }
                        StudioButton { text: qsTr("Reset bar"); quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"status_bar",value:"clear"}) }
                        StudioButton { text: qsTr("Face ID match"); quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"biometric",value:"match"}) }
                        StudioButton { text: qsTr("Shake"); quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"shake"}) }
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true; spacing: Theme.gapXs
                    StudioSection { text: qsTr("Performance & apps") }
                    Flow {
                        Layout.fillWidth: true; spacing: Theme.gapXs
                        StudioButton { text: qsTr("Fast 2x mode"); quiet: true; tip: qsTr("Draw 3x Retina displays at 2x for lower GPU load (next boot)"); onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"fidelity",value:"fast"}) }
                        StudioButton { text: qsTr("Native 3x mode"); quiet: true; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"fidelity",value:"high"}) }
                        StudioButton { text: qsTr("Install .app / .ipa"); iconName: "files"; onClicked: appPicker.open() }
                    }
                }
                ColumnLayout {
                    Layout.fillWidth: true; spacing: Theme.gapXs
                    StudioSection { text: qsTr("Clone & saved state (when off)") }
                    RowLayout {
                        Layout.fillWidth: true; spacing: Theme.gapXs
                        StudioTextField { id: cloneNameField; Layout.fillWidth: true; font.family: Theme.mono; placeholderText: qsTr("New simulator name") }
                        StudioButton { text: qsTr("Clone"); enabled: cloneNameField.text.trim().length>0; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"clone",value:cloneNameField.text.trim()}) }
                    }
                    RowLayout {
                        Layout.fillWidth: true; spacing: Theme.gapXs
                        StudioTextField { id: savedNameField; Layout.fillWidth: true; font.family: Theme.mono; placeholderText: qsTr("Saved state name") }
                        StudioButton { text: qsTr("Save state"); quiet: true; enabled: savedNameField.text.trim().length>0; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"saved_save",value:savedNameField.text.trim()}) }
                        StudioButton { text: qsTr("Restore"); quiet: true; enabled: savedNameField.text.trim().length>0; onClicked: view.request("ios.sim.control",{device:view.managing.id,action:"saved_restore",value:savedNameField.text.trim()}) }
                    }
                }
                Rectangle { Layout.fillWidth: true; implicitHeight: 1; color: Theme.subtle }
                ColumnLayout {
                    Layout.fillWidth: true; spacing: Theme.gapXs
                    StudioSection { text: qsTr("Delete simulator") }
                    Text {
                        Layout.fillWidth: true
                        text: qsTr("Type %1 to delete this simulator and free its disk space.").arg(view.managing.name || "")
                        color: Theme.muted; font.pixelSize: Theme.fontSmall; wrapMode: Text.WordWrap
                    }
                    RowLayout {
                        Layout.fillWidth: true; spacing: Theme.gapXs
                        StudioTextField { id: deleteConfirmField; Layout.fillWidth: true; font.family: Theme.mono; placeholderText: view.managing.name || "" }
                        StudioButton {
                            text: view.deleting ? qsTr("Deleting…") : qsTr("Delete")
                            enabled: !view.deleting && deleteConfirmField.text.trim()===view.managing.name
                            onClicked: {
                                view.deleting=true
                                view.request("ios.sim.delete",{device:view.managing.id,confirm:deleteConfirmField.text.trim(),stop:true})
                            }
                        }
                    }
                }
            }
        }
        standardButtons: Dialog.Close
    }

    FileChooserDialog {
        id: xcodePicker
        caption: qsTr("Choose Xcode.xip")
        nameFilters: [qsTr("Xcode archives (*.xip)"), qsTr("All files (*)")]
        onAccepted: if(selectedPath)view.request("ios.sim.setup_xcode",{xcode_xip:selectedPath})
    }

    FileChooserDialog {
        id: appPicker
        caption: qsTr("Choose iOS app (.ipa or .app)")
        nameFilters: [qsTr("Apple apps (*.ipa *.app)"), qsTr("All files (*)")]
        onAccepted: if(selectedPath && view.managing.id)view.request("ios.sim.install_app",{device:view.managing.id,path:selectedPath})
    }
}
