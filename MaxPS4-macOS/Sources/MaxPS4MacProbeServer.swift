import Foundation
import Network
import AppKit

// The boot probe's live page, served by the Mac app itself on 127.0.0.1 with
// `--serve <port>` (8765 like the Linux probe's live.py). Same routes:
//   GET /            the page
//   GET /latest.png  the newest image (Metal), JPEG, at most one a second and
//                    only while the page is open
//   GET /status      {"frame", "count", "flips", "fps", "press", "dropped", "sound",
//                     "running", "ended", "idle" (seconds since the last image),
//                     "session" (1, then +1 per restart), "sessionFlips"}
//   GET /report      the session's report (large: apart from /status)
//   GET /log         the last 40 lines of the probe's log
// and one more, to play from the page:
//   GET /pad?buttons=cross,up&lx=0&ly=128&ms=250  holds them that long
//       (and stops the automatic presses)
//   GET /press?on=1|0  starts or stops the automatic presses
//   GET /sound?on=1|0  sound on or off (off at start)
//   GET /restart       starts the game again (after it stopped or stalled)
//   GET /quit          quits MaxPS4 (the app has no window or Dock icon with --serve)
final class MaxPS4MacProbeServer {
    static let shared: MaxPS4MacProbeServer? = MaxPS4MacLaunch.serve.map { MaxPS4MacProbeServer(port: $0) }

    let port: UInt16
    private var listener: NWListener?
    private let queue = DispatchQueue(label: "com.enermaxfr.maxps4.probe-server", qos: .utility)

    init(port: UInt16) { self.port = port }

    func start() {
        guard listener == nil, let probe = MaxPS4MacProbe.shared, let port = NWEndpoint.Port(rawValue: port) else { return }
        do {
            let parameters = NWParameters.tcp
            parameters.requiredLocalEndpoint = .hostPort(host: "127.0.0.1", port: port)
            parameters.allowLocalEndpointReuse = true
            let listener = try NWListener(using: parameters)
            listener.newConnectionHandler = { [weak self] connection in
                guard let self else { connection.cancel(); return }
                connection.start(queue: self.queue)
                self.receive(connection, probe: probe, buffer: Data())
            }
            listener.stateUpdateHandler = { state in
                switch state {
                case .ready: MaxPS4MacProbe.log("sonde Metal : page en direct sur http://127.0.0.1:\(port)")
                case .failed(let error): MaxPS4MacProbe.log("sonde Metal : page impossible sur le port \(port) (\(error))")
                default: break
                }
            }
            listener.start(queue: queue)
            self.listener = listener
        } catch {
            MaxPS4MacProbe.log("sonde Metal : page impossible sur le port \(port) (\(error))")
        }
    }

    private func receive(_ connection: NWConnection, probe: MaxPS4MacProbe, buffer: Data) {
        connection.receive(minimumIncompleteLength: 1, maximumLength: 16384) { [weak self] data, _, complete, error in
            guard let self else { connection.cancel(); return }
            var buffer = buffer
            if let data { buffer.append(data) }
            if let end = buffer.range(of: Data("\r\n\r\n".utf8)) {
                let head = String(decoding: buffer[..<end.lowerBound], as: UTF8.self)
                let target = head.split(separator: "\r\n").first?.split(separator: " ").dropFirst().first.map(String.init) ?? "/"
                self.answer(target, probe: probe, on: connection)
            } else if complete || error != nil || buffer.count > 65536 {
                connection.cancel()
            } else {
                self.receive(connection, probe: probe, buffer: buffer)
            }
        }
    }

    private func answer(_ target: String, probe: MaxPS4MacProbe, on connection: NWConnection) {
        let components = URLComponents(string: target)
        let path = components?.path ?? "/"
        let query = Dictionary((components?.queryItems ?? []).map { ($0.name, $0.value ?? "") }, uniquingKeysWith: { $1 })
        let state = probe.snapshot()
        let health = probe.health()
        probe.pageAsked()
        switch path {
        case "/":
            send(connection, type: "text/html; charset=utf-8", body: Data(Self.page.utf8))
        case "/latest.png", "/latest.jpg": // JPEG under both names (live.py's route kept)
            if let latest = state.latest {
                send(connection, type: "image/jpeg", body: latest.png)
            } else {
                send(connection, status: "404 Not Found", type: "text/plain; charset=utf-8", body: Data("pas encore d'image\n".utf8))
            }
        case "/status":
            let object: [String: Any] = [
                "frame": state.latest.map { Int($0.flip) } ?? -1, "count": state.count,
                "flips": Int(state.flips), "press": probe.pressing, "fps": (state.fps * 10).rounded() / 10, "dropped": probe.droppedCaptures, "sound": probe.sound,
                "running": health.running, "ended": health.ended, "idle": Int(health.idle),
                "session": health.session, "sessionFlips": Int(health.sessionFlips),
            ]
            let body = (try? JSONSerialization.data(withJSONObject: object)) ?? Data("{}".utf8)
            send(connection, type: "application/json", body: body)
        case "/sound":
            let on = query["on"] == "1"
            DispatchQueue.main.async { MaxPS4GameAudio.muted = !on }
            send(connection, type: "text/plain; charset=utf-8", body: Data((on ? "son activé\n" : "son coupé\n").utf8))
        case "/restart":
            DispatchQueue.main.async { NotificationCenter.default.post(name: MaxPS4MacProbe.restart, object: nil) }
            send(connection, type: "text/plain; charset=utf-8", body: Data("redémarrage du jeu\n".utf8))
        case "/quit":
            send(connection, type: "text/plain; charset=utf-8", body: Data("arrêt de MaxPS4\n".utf8))
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                MaxPS4MacProbe.log("sonde Metal : arrêt demandé depuis la page")
                MaxPS4MacQuit.now(reason: "quit from the live page")
            }
        case "/report":
            send(connection, type: "text/plain; charset=utf-8", body: Data(state.report.utf8))
        case "/log":
            send(connection, type: "text/plain; charset=utf-8", body: Data((state.lines.joined(separator: "\n") + "\n").utf8))
        case "/pad":
            let names = (query["buttons"] ?? "").split(separator: ",").map { $0.trimmingCharacters(in: .whitespaces).lowercased() }
            var buttons: UInt32 = 0
            var unknown: [String] = []
            for name in names where !name.isEmpty {
                if let bit = Self.buttons[name] { buttons |= bit } else { unknown.append(name) }
            }
            let lx = query["lx"].flatMap { UInt8($0) }, ly = query["ly"].flatMap { UInt8($0) }
            let seconds = min(max(Double(query["ms"] ?? "") ?? 200, 16), 10000) / 1000
            DispatchQueue.main.async { probe.hold(buttons: buttons, lx: lx, ly: ly, seconds: seconds) }
            let text = unknown.isEmpty ? "ok\n" : "inconnus : \(unknown.joined(separator: ", "))\n"
            send(connection, status: unknown.isEmpty ? "200 OK" : "400 Bad Request", type: "text/plain; charset=utf-8", body: Data(text.utf8))
        case "/press":
            let on = query["on"] == "1"
            DispatchQueue.main.async { probe.setPress(on) }
            send(connection, type: "text/plain; charset=utf-8", body: Data((on ? "activés\n" : "arrêtés\n").utf8))
        default:
            send(connection, status: "404 Not Found", type: "text/plain; charset=utf-8", body: Data("introuvable\n".utf8))
        }
    }

    private func send(_ connection: NWConnection, status: String = "200 OK", type: String, body: Data) {
        var response = Data("HTTP/1.1 \(status)\r\nContent-Type: \(type)\r\nContent-Length: \(body.count)\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n".utf8)
        response.append(body)
        connection.send(content: response, completion: .contentProcessed { _ in connection.cancel() })
    }

    static let buttons: [String: UInt32] = [
        "cross": MaxPS4PadState.cross, "circle": MaxPS4PadState.circle, "square": MaxPS4PadState.square,
        "triangle": MaxPS4PadState.triangle, "options": MaxPS4PadState.options, "touchpad": MaxPS4PadState.touchpad,
        "up": MaxPS4PadState.up, "down": MaxPS4PadState.down, "left": MaxPS4PadState.left, "right": MaxPS4PadState.right,
        "l1": MaxPS4PadState.l1, "r1": MaxPS4PadState.r1, "l2": MaxPS4PadState.l2, "r2": MaxPS4PadState.r2,
        "l3": MaxPS4PadState.l3, "r3": MaxPS4PadState.r3,
    ]

    // live.py's page, with the frame rate and buttons that send /pad.
    static let page = """
    <!doctype html><html lang="fr"><head><meta charset="utf-8"><title>MaxPS4 - sonde Metal en direct</title>
    <style>
    body{background:#111;color:#ddd;font:14px -apple-system,sans-serif;margin:0;padding:12px}
    h1{font-size:18px;margin:0 0 8px} #info{margin:0 0 8px;color:#aaa}
    #img{max-width:100%;max-height:66vh;display:block;margin:0 auto 8px;background:#000}
    #pad{display:flex;flex-wrap:wrap;gap:6px;justify-content:center;margin:0 0 8px}
    #pad button{background:#333;color:#eee;border:1px solid #555;border-radius:6px;padding:6px 10px;font-size:14px;cursor:pointer}
    #pad button:active{background:#555}
    #report{color:#9cf;font:12px monospace;white-space:pre-wrap;margin:0 0 6px}
    #log{background:#000;color:#3f3;font:12px monospace;height:20vh;overflow:auto;margin:0;padding:6px}
    </style></head><body>
    <h1>MaxPS4 - sonde Metal en direct</h1>
    <div id="info">…</div>
    <div id="alert" style="display:none;background:#622;color:#fff;padding:8px;border-radius:6px;margin:0 0 8px"><span id="alerttext"></span> <button onclick="fetch('/restart')">Redémarrer le jeu</button></div>
    <img id="img" alt="">
    <div id="pad"></div>
    <div id="report"></div>
    <pre id="log"></pre>
    <script>
    const pad=document.getElementById('pad');
    const keys=[['✕','cross'],['○','circle'],['□','square'],['△','triangle'],['↑','up'],['↓','down'],['←','left'],['→','right'],
      ['L1','l1'],['R1','r1'],['L2','l2'],['R2','r2'],['Options','options'],['Pavé','touchpad']];
    for(const [label,name] of keys){const b=document.createElement('button');b.textContent=label;b.onclick=()=>fetch('/pad?buttons='+name+'&ms=250');pad.appendChild(b);}
    const sticks=[['Avancer',128,0],['Reculer',128,255],['Gauche',0,128],['Droite',255,128]];
    for(const [label,lx,ly] of sticks){const b=document.createElement('button');b.textContent=label+' 1 s';b.onclick=()=>fetch('/pad?lx='+lx+'&ly='+ly+'&ms=1000');pad.appendChild(b);}
    const auto=document.createElement('button');auto.id='auto';pad.appendChild(auto);
    auto.onclick=()=>fetch('/press?on='+(auto.dataset.on==='1'?'0':'1')).then(tick1);
    const sound=document.createElement('button');pad.appendChild(sound);
    sound.onclick=()=>fetch('/sound?on='+(sound.dataset.on==='1'?'0':'1')).then(tick1);
    const stop=document.createElement('button');stop.textContent='Arrêter MaxPS4';stop.style.background='#622';
    stop.onclick=()=>{if(confirm('Arrêter MaxPS4 ?'))fetch('/quit');};pad.appendChild(stop);
    const keymap={Enter:'cross',' ':'cross',Backspace:'circle',f:'square',r:'triangle',Tab:'options',ArrowUp:'up',ArrowDown:'down',ArrowLeft:'left',ArrowRight:'right'};
    document.addEventListener('keydown',e=>{const n=keymap[e.key];if(n){e.preventDefault();fetch('/pad?buttons='+n+'&ms=200');}});
    let shown=-2, lastFlips=-1, ticks=0, reportText='';
    async function tick(){
      try{
        const s=await (await fetch('/status')).json();
        document.getElementById('info').textContent='Image '+s.frame+' · '+s.count+' images enregistrées · '+s.flips+' présentées · '+s.fps+' images/s · '+new Date().toLocaleTimeString();
        // Images keep arriving but none is shown: the window is hidden or covered.
        const hidden=lastFlips>=0&&s.flips>lastFlips&&s.fps===0;lastFlips=s.flips;
        const alert=document.getElementById('alert');
        const why=!s.running?'Session arrêtée'+(s.ended?' : '+s.ended:'')+'.':(s.idle>=20?'Le jeu ne produit plus d\\'image depuis '+s.idle+' s (bloqué ?).':'');
        alert.style.display=why?'block':'none';document.getElementById('alerttext').textContent=why;
        if(ticks++%5===0)reportText=await (await fetch('/report')).text();
        document.getElementById('report').textContent=(hidden?'⚠ La présentation est à 0 images/s : la fenêtre MaxPS4 est masquée (normal en arrière-plan, la page continue).\\n':'')+reportText;
        auto.dataset.on=s.press?'1':'0';auto.textContent='Appuis auto : '+(s.press?'oui':'non');
        sound.dataset.on=s.sound?'1':'0';sound.textContent='Son : '+(s.sound?'oui':'non');
        if(s.frame!==shown&&s.frame>=0){shown=s.frame;document.getElementById('img').src='/latest.png?'+s.frame;}
        const log=document.getElementById('log');const t=await (await fetch('/log')).text();
        if(log.textContent!==t){log.textContent=t;log.scrollTop=log.scrollHeight;}
      }catch(e){document.getElementById('info').textContent='sonde arrêtée ('+new Date().toLocaleTimeString()+')';}
      setTimeout(tick,1000);
    }
    async function tick1(){try{const s=await (await fetch('/status')).json();auto.dataset.on=s.press?'1':'0';auto.textContent='Appuis auto : '+(s.press?'oui':'non');sound.dataset.on=s.sound?'1':'0';sound.textContent='Son : '+(s.sound?'oui':'non');}catch(e){}}
    tick();
    </script></body></html>
    """
}
