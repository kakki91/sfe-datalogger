/*
 *---------------------------------------------------------------------------------
 *
 * Copyright (c) 2022-2024, SparkFun Electronics Inc.
 *
 * SPDX-License-Identifier: MIT
 *
 *---------------------------------------------------------------------------------
 */

#include "sfeDLWebServer.h"
#include <ArduinoJson.h>
#include <Flux/flxSerial.h>
#include <Flux/flxUtils.h>
#include <time.h>

#include <ESPmDNS.h>

const int kWebServerFilesPerPage = 20;

const uint32_t kWebServerLogoutInactivity = 300000;

const uint32_t kWebServerJobCheckTimeout = 60000;

const char *kWebServerAuthRelm = "SFE-DataLogger";

///////////////////////////////////////////////////////////////////////////////////////////////
// index.html file - This is the minified version of dl_filebrowser.html. See that file for page development and
// how to minify the web page.
//
static const char *_indexHTML = R"literal(
<!doctypehtml><title>SparkFun DataLogger IoT</title><style>body{font-family:Helvetica,sans-serif;font-size:12px;color:#333;background-color:#fff}h1{text-align:left;color:#333}table{width:100%;border-collapse:collapse;border:0}td{padding:5px 5px;text-align:left;font-size:16px}tbody tr:hover{background-color:#dcdcdc}th{padding:10px 10px;text-align:left;border:0;font-size:20px;font-weight:700}a,a:active,a:visited{color:#333;text-decoration:underline;font-weight:400}.navbar{overflow:hidden;background-color:#333;position:relative;bottom:0;width:100%}.navbtn{float:left;display:block;color:#f2f2f2;text-align:center;padding:14px 16px;text-decoration:none;font-size:17px;cursor:pointer;border:none;background-color:#333}.navbtn:hover{background:#f1f1f1;color:#000}.navbtn:active{background-color:grey;color:#fff}.navbtn:disabled{background-color:#333;color:grey;cursor:not-allowed;pointer-events:none}.main{padding:16px;margin-bottom:30px}.parent{overflow:hidden;width:80%}.branding{float:right;color:#fff;padding:14px 16px}</style><h1>Available Log Files</h1><div class="parent"><table id="tbl"><thead><tr><th style="width:40%">File<th>Size<th>Date<tbody></table><div class="navbar"><div class="navbar"><button class="navbtn"id="prev">Previous</button> <button class="navbtn"id="next">Next</button><div class="branding">SparkFun - DataLogger IoT</div></div></div><script>var theWS,_pg=0;function getPage(e){2==theWS.readyState||3==theWS.readyState?(_pg=e,setupWS()):theWS.send(JSON.stringify({ty:1,pg:e}))}function setupWS(){(theWS=new WebSocket("ws://"+window.location.host+"/ws")).onopen=e=>{getPage(_pg)},theWS.onmessage=e=>{try{var t=JSON.parse(e.data)}catch(e){return void console.log("results corrupt")}var e=document.querySelectorAll("tbody")[0],a=document.createElement("tbody");t.files.forEach(e=>{var t=document.createElement("tr"),n=document.createElement("td"),d=document.createElement("a"),d=(d.innerHTML=e.name,d.href="/dl/"+e.name,d.download=e.name,d.title="Download "+e.name,n.appendChild(d),t.appendChild(n),document.createElement("td")),n=(d.appendChild(document.createTextNode(e.size)),t.appendChild(d),document.createElement("td"));n.appendChild(document.createTextNode(e.time)),t.appendChild(n),a.append(t)}),document.getElementById("tbl").replaceChild(a,e),_pg=t.page,document.getElementById("prev").disabled=0==_pg,document.getElementById("next").disabled=t.count<20}}window.onload=function(){var e=document.getElementById("next");e.addEventListener("click",e=>{getPage(_pg+1)}),(e=document.getElementById("prev")).addEventListener("click",e=>{0<_pg&&getPage(_pg-1)}),setupWS()}</script></div>
)literal";

//-------------------------------------------------------------------------

/**
 * @brief      Check if we need to ask for auth info from the browser
 *
 * @param      request  The request from the client
 *
 * @return     true on auth okay, false on auth check failed.
 */
bool sfeDLWebServer::checkAuthState(AsyncWebServerRequest *request)
{
    // do we have some auth setup
    if (authUsername().length() > 0)
    {
        // Time to do auth - w
        // do we need to request auth? First time setting up or our logout timer transpired?
        if (!request->authenticate(authUsername().c_str(), authPassword().c_str(), kWebServerAuthRelm) || _bDoLogout)
        {
            _bDoLogout = false;

            // on some browsers, auth of the web page doesn't auth the web-socket connection. So we manage
            // this here. If we are not auth for a web page, we make sure auth is set for socket.
            //
            if (_pWebSocket)
                _pWebSocket->setAuthentication(authUsername().c_str(), authPassword().c_str());

            request->requestAuthentication(kWebServerAuthRelm);
            return false;
        }
        else
        {
            // we are auth'd - disable auth on the web socket
            if (_pWebSocket)
                _pWebSocket->setAuthentication("", "");
        }
    }

    // we had activity - update out watchdog point
    _loginTicks = millis();
    return true;
}

//-------------------------------------------------------------------------
// Broadcast live sensor values to all websocket clients
//-------------------------------------------------------------------------
void sfeDLWebServer::sendLiveData()
{
    if (!_pWebSocket)
        return;

    DynamicJsonDocument jDoc(4096);
    jDoc["ts"] = (uint64_t)time(nullptr);

    JsonArray ja = jDoc.createNestedArray("devices");

    // Iterate devices
    flxDeviceContainer devs = flux.connectedDevices();
    for (auto device : devs)
    {
        // Skip devices without output params
        if (device->nOutputParameters() == 0)
            continue;

        JsonObject jDev = ja.createNestedObject();
        jDev["name"] = device->name();

        JsonObject jParams = jDev.createNestedObject("params");

        // get output parameters - skip arrays
        auto &plist = device->getOutputParameters();
        for (auto p : plist)
        {
            if (!p || !p->enabled())
                continue;

            // skip arrays
            if (p->flags() & 0x01)
                continue;

            const char *pname = p->name();
            if (!pname)
                continue;

            // accessor() returns a pointer to the concrete parameter (scalar)
            flxParameterOut *acc = p->accessor();
            if (!acc)
                continue;

            // cast to scalar/out interface so we can call type-specific getters
            flxParameterOutScalar *ps = static_cast<flxParameterOutScalar *>(acc);

            switch (p->type())
            {
            case flxTypeBool:
                jParams[pname] = ps->getBool();
                break;
            case flxTypeUInt8:
            case flxTypeUInt16:
            case flxTypeUInt32:
                jParams[pname] = ps->getUInt32();
                break;
            case flxTypeInt8:
            case flxTypeInt16:
            case flxTypeInt32:
                jParams[pname] = ps->getInt32();
                break;
            case flxTypeFloat:
                jParams[pname] = ps->getFloat();
                break;
            case flxTypeDouble:
                jParams[pname] = ps->getDouble();
                break;
            case flxTypeString:
                jParams[pname] = ps->getString();
                break;
            default:
                jParams[pname] = ps->getString();
                break;
            }
        }
    }

    std::string s;
    serializeJson(jDoc, s);
    _pWebSocket->textAll(s.c_str());
}

//-------------------------------------------------------------------------
/**
 * @brief      Called to setup the internal web server
 *
 * @return     True on success
 */
bool sfeDLWebServer::setupServer(void)
{
    if (_pWebServer)
        return true;

    // The web server can't be shutdown and then restarted (haven't fully figured this out)
    // so if it was shutdown...
    if (_wasShutdown)
    {
        flxLog_N("");
        flxSerial.textToYellow();
        flxLog_N("\tNOTE: The system must be restarted to start the web server once it's been shutdown.");
        flxSerial.textToNormal();

        return false;
    }

    _pWebServer = new AsyncWebServer(80);
    if (!_pWebServer)
    {
        flxLog_E(F("%s: Failure to allocate web server"), name());
        return false;
    }
    _pWebSocket = new AsyncWebSocket("/ws");
    if (!_pWebSocket)
    {
        flxLog_E(F("%s: Failure to allocate web socket"), name());
        delete _pWebServer;
        _pWebServer = nullptr;
        return false;
    }
    _loginTicks = 0;
    // hey, we have a web socket - yay
    _pWebSocket->onEvent([this](AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg,
                                uint8_t *data,
                                size_t len) { return this->onEventDerived(server, client, type, arg, data, len); });

    _pWebServer->addHandler(_pWebSocket);

    if (authUsername().length() > 0)
        _pWebSocket->setAuthentication(authUsername().c_str(), authPassword().c_str());

    // do a simple callback for now.

    // for our home page - just send the home page text (above)
    _pWebServer->on("/", HTTP_GET, [this](AsyncWebServerRequest *request) {
        //
        //
        // Authorization check - if it fails return
        if (!checkAuthState(request))
            return;

        // update activity/login ticks
        _loginTicks = millis();
        request->send(200, "text/html", _indexHTML);
        flxSendEvent(flxEvent::kOnSystemActivity);
    });

    // Setup the handler for downloading file
    _pWebServer->on("/dl", HTTP_GET, [this](AsyncWebServerRequest *request) {
        //
        //
        //// Authorization check - if it fails return
        if (!checkAuthState(request))
            return;

        flxSendEvent(flxEvent::kOnSystemActivity);
        // get the file from the URL - move type to std.
        std::string theURL = request->url().c_str();
        std::string::size_type n = theURL.rfind('/');

        if (n == theURL.npos)
        {
            flxLog_I("No file in URL");
            request->send_P(404, "text/plain", "File not found");
            return;
        }

        // send the file..
        std::string theFile = theURL.substr(n);
        // flxLog_I(F("URL: %s, File: %s"), theURL.c_str(), theFile.c_str());

        FS theFS = _fileSystem->fileSystem();
        request->send(theFS, theFile.c_str(), "text/plain", true);
    });

    // Compact live sensor page (minified) — subscribes to websocket ty==2
    static const char *liveHTML = R"literal(
    <!doctypehtml><html lang="en"><meta charset="UTF-8"><meta name="viewport"content="width=device-width,initial-scale=1"><title>Marine Shaft Power Meter</title><style>*{margin:0;padding:0;box-sizing:border-box}body{font-family:'Segoe UI',Tahoma,Geneva,Verdana,sans-serif;background:linear-gradient(135deg,#0f2027 0,#203a43 50%,#2c5364 100%);min-height:100vh;display:flex;flex-direction:column;align-items:center;padding:20px;color:#fff}.container{max-width:1400px;width:100%}h1{text-align:center;margin-bottom:10px;font-size:2.5em;text-shadow:2px 2px 4px rgba(0,0,0,.5)}.board-id{text-align:center;font-size:.9em;color:rgba(255,255,255,.6);margin-bottom:30px}.controls{background:rgba(255,255,255,.1);padding:20px;border-radius:10px;margin-bottom:30px;backdrop-filter:blur(10px);border:1px solid rgba(255,255,255,.2);transition:max-height .35s ease;overflow:hidden;max-height:500px}.controls.hidden{max-height:0;padding:0;border-radius:0;margin-bottom:0;border:0}.toggle-btn{background:rgba(255,255,255,.12);border:1px solid rgba(255,255,255,.25);color:#fff;padding:12px 22px;border-radius:8px;cursor:pointer;font-size:1.05em;font-weight:500;backdrop-filter:blur(8px);transition:all .25s ease}.toggle-btn:hover{background:rgba(255,255,255,.25);transform:translateY(-2px)}.toggle-btn:active{background:rgba(255,255,255,.18);transform:translateY(0)}.input-group{display:flex;align-items:center;gap:15px;flex-wrap:wrap}.input-group .control-row{display:flex;flex-direction:column;margin-bottom:10px}.input-group label{font-size:14px;margin-bottom:4px}.input-group input{padding:6px;font-size:14px;border-radius:4px;border:1px solid #555}label{font-size:1.1em;font-weight:500}input[type=number]{padding:10px 15px;border:none;border-radius:5px;font-size:1em;width:150px;background:rgba(255,255,255,.9)}.main-grid{display:grid;grid-template-columns:2fr 1fr;gap:30px;margin-bottom:30px}.gauges{display:grid;grid-template-columns:1fr 1fr;gap:20px}.gauge-container{background:rgba(255,255,255,.1);padding:30px;border-radius:15px;backdrop-filter:blur(10px);text-align:center;border:1px solid rgba(255,255,255,.2)}.gauge-title{font-size:1.5em;margin-bottom:20px;font-weight:600;color:#fff}canvas{max-width:100%;height:auto}.gauge-value{font-size:1.5em;margin-top:10px;font-weight:700;color:#4fc3f7}.power-display{background:rgba(255,255,255,.1);padding:40px;border-radius:15px;backdrop-filter:blur(10px);text-align:center;border:1px solid rgba(255,255,255,.2);display:flex;flex-direction:column;justify-content:center}.power-value{font-size:4em;font-weight:700;margin:20px 0;text-shadow:2px 2px 4px rgba(0,0,0,.3);color:gold}.power-unit{font-size:1.5em;color:rgba(255,255,255,.8)}.side-info{display:flex;flex-direction:column;gap:20px}.info-panel{background:rgba(255,255,255,.1);padding:20px;border-radius:10px;backdrop-filter:blur(10px);border:1px solid rgba(255,255,255,.2)}.info-title{font-size:1.2em;margin-bottom:15px;font-weight:600;display:flex;align-items:center;gap:10px}.info-grid{display:grid;gap:10px}.info-item{background:rgba(255,255,255,.1);padding:12px;border-radius:8px;display:flex;justify-content:space-between;align-items:center}.info-label{font-size:.85em;color:rgba(255,255,255,.7)}.info-value{font-size:1.1em;font-weight:700;color:#4fc3f7}.status{text-align:center;padding:10px;margin-bottom:20px;border-radius:5px;font-weight:500}.status.connected{background:rgba(46,204,113,.3)}.status.disconnected{background:rgba(231,76,60,.3)}@media (max-width:1200px){.main-grid{grid-template-columns:1fr}.gauges{grid-template-columns:1fr}}@media (max-width:768px){h1{font-size:1.8em}.power-value{font-size:2.5em}}</style><div class="container"><h1>⚙️ Marine Shaft Power Meter</h1><div class="status disconnected"id="status">Disconnected - Waiting for data...</div><div class="main-grid"><div class="gauges"><div class="gauge-container"><div class="gauge-title">RPM</div><canvas id="rpmGauge"width="300"height="200"></canvas><div class="gauge-value"id="rpmValue">0</div></div><div class="gauge-container"><div class="gauge-title">Torque</div><canvas id="torqueGauge"width="300"height="200"></canvas><div class="gauge-value"id="torqueValue">0 Nm</div></div><div class="gauge-container"style="grid-column:1/-1"><div class="gauge-title">Shaft Power</div><div class="power-value"id="powerValue">0.00</div><div class="power-unit">Watts</div></div></div><div class="side-info"><div class="info-panel"><div class="info-title">🔋 Battery</div><div class="info-grid"><div class="info-item"><span class="info-label">Voltage</span> <span class="info-value"id="batteryVoltage">-- V</span></div><div class="info-item"><span class="info-label">Charge</span> <span class="info-value"id="batteryCharge">-- %</span></div><div class="info-item"><span class="info-label">Change Rate</span> <span class="info-value"id="batteryRate">-- %/hr</span></div></div></div><div class="info-panel"><div class="info-title">🕐 Time</div><div class="info-grid"><div class="info-item"><span class="info-label">Date</span> <span class="info-value"id="datetime">--</span></div></div></div><button id="toggleControlsBtn"class="toggle-btn">Hide Controls</button><div class="controls"><div class="input-group"><div class="control-row"><label for="scalingFactor">Torque Scaling Factor:</label> <input type="number"id="scalingFactor"value="1.0"step="0.01"min="0"></div><div class="control-row"><label for="weightOffset">Weight Offset:</label> <input type="number"id="weightOffset"value="0.0"step="0.01"></div><div class="control-row"><label for="maxRPM">Max RPM:</label> <input type="number"id="maxRPM"value="200"step="1"></div><div class="control-row"><label for="maxTorque">Max Torque:</label> <input type="number"id="maxTorque"value="20000"step="1"></div></div></div></div></div></div><script>let scalingFactor=1,weightOffset=0,maxRPM=200,maxTorque=2e4,controlsDiv=(document.getElementById("scalingFactor").addEventListener("input",t=>{scalingFactor=parseFloat(t.target.value)||1}),document.getElementById("weightOffset").addEventListener("input",t=>{weightOffset=parseFloat(t.target.value)||0}),document.getElementById("maxRPM").addEventListener("input",t=>{maxRPM=parseFloat(t.target.value)||0}),document.getElementById("maxTorque").addEventListener("input",t=>{maxTorque=parseFloat(t.target.value)||0}),document.querySelector(".controls")),toggleBtn=document.getElementById("toggleControlsBtn");function drawGauge(t,e,n,o){var a=t.getContext("2d"),s=t.width,t=t.height,r=s/2,d=t-20,c=.7*Math.min(s,t)/2,t=(a.clearRect(0,0,s,t),a.beginPath(),a.arc(r,d,c,Math.PI,2*Math.PI),a.strokeStyle="rgba(255, 255, 255, 0.15)",a.lineWidth=25,a.stroke(),Math.min(e/n,1)),e=Max(0,Math.PI+t*Math.PI),n=a.createLinearGradient(0,0,s,0);n.addColorStop(0,o),n.addColorStop(1,o+"cc"),a.beginPath(),a.arc(r,d,c,Math.PI,e),a.strokeStyle=n,a.lineWidth=25,a.lineCap="round",a.stroke();for(let t=0;t<=10;t++){var i=Math.PI+t/10*Math.PI,l=c-15,m=t%5==0?c-30:c-22;a.beginPath(),a.moveTo(r+Math.cos(i)*l,d+Math.sin(i)*l),a.lineTo(r+Math.cos(i)*m,d+Math.sin(i)*m),a.strokeStyle="rgba(255, 255, 255, 0.5)",a.lineWidth=t%5==0?3:1,a.stroke()}a.beginPath(),a.arc(r,d,12,0,2*Math.PI),a.fillStyle="#2c3e50",a.fill(),a.strokeStyle="#fff",a.lineWidth=3,a.stroke();s=Max(0,Math.PI+t*Math.PI);a.beginPath(),a.moveTo(r,d),a.lineTo(r+Math.cos(s)*(c-20),d+Math.sin(s)*(c-20)),a.strokeStyle="#fff",a.lineWidth=4,a.lineCap="round",a.stroke()}function processData(t){try{let e={};(t.devices||[]).forEach(t=>{e[t.name]=t.params||{}});var n=e.ISM330?.["Gyro X (milli-dps)"]||0,o=e.ISM330?.["Gyro Y (milli-dps)"]||0,a=e.ISM330?.["Gyro Z (milli-dps)"]||0,s=Math.sqrt(n**2+o**2+a**2)/6e3,r=((e.NAU7802?.Weight||0)-weightOffset)*scalingFactor,d=2*r*Math.PI*s/60,c=(drawGauge(document.getElementById("rpmGauge"),s,maxRPM,"#4fc3f7"),drawGauge(document.getElementById("torqueGauge"),r,maxTorque,"#ff6b6b"),document.getElementById("rpmValue").textContent=s.toFixed(2),document.getElementById("torqueValue").textContent=r.toFixed(2)+" Nm",document.getElementById("powerValue").textContent=d.toFixed(2),e.MAX17048&&(document.getElementById("batteryVoltage").textContent=e.MAX17048["Voltage (V)"].toFixed(2)+" V",document.getElementById("batteryCharge").textContent=e.MAX17048["State Of Charge (%)"].toFixed(1)+" %",document.getElementById("batteryRate").textContent=e.MAX17048["Change Rate (%/hr)"].toFixed(1)+" %/hr"),e.RV8803?.["Read ISO8601 DateTime (YYYY-MM-DDTHH:MM:SS)"]);c&&(document.getElementById("datetime").textContent=c.replace("T"," ")),document.getElementById("status").className="status connected",document.getElementById("status").textContent="Connected - Live Data"}catch(t){console.error("Error processing data:",t)}}function connectWebSocket(){let t=new WebSocket("ws://"+location.host+"/ws");t.onopen=()=>{document.getElementById("status").className="status connected",document.getElementById("status").textContent="Connected - Subscribing",t.send(JSON.stringify({ty:2,action:"subscribe"}))},t.onmessage=t=>{processData(JSON.parse(t.data))},t.onerror=t=>{console.error("WebSocket error:",t),document.getElementById("status").className="status disconnected",document.getElementById("status").textContent="Connection error"},t.onclose=()=>{document.getElementById("status").className="status disconnected",document.getElementById("status").textContent="Disconnected - Reconnecting...",setTimeout(connectWebSocket,3e3)},window.addEventListener("beforeunload",()=>{t&&1===t.readyState&&t.send(JSON.stringify({ty:2,action:"unsubscribe"}))})}toggleBtn.addEventListener("click",()=>{controlsDiv.classList.toggle("hidden"),toggleBtn.textContent=controlsDiv.classList.contains("hidden")?"Show Controls":"Hide Controls"}),connectWebSocket()</script>
    )literal";
    _pWebServer->on("/live", HTTP_GET, [this](AsyncWebServerRequest *request) {
        if (!checkAuthState(request))
            return;
        _loginTicks = millis();
        request->send(200, "text/html", liveHTML);
        flxSendEvent(flxEvent::kOnSystemActivity);
    });

    flxLog_I(F("%s: Web server started"), name());
    _pWebServer->begin();

    // MDNS?
    startMDNS();

    // job/timer for when we should check login state
    _jobCheckLogin.setup("webserver", kWebServerJobCheckTimeout, this, &sfeDLWebServer::checkLogin);
    flxAddJobToQueue(_jobCheckLogin);

    return true;
}
//-------------------------------------------------------------------------
void sfeDLWebServer::shutdownServer(void)
{
    if (_pWebServer)
    {

        if (_pWebSocket)
        {
            _pWebServer->removeHandler(_pWebSocket);
            // remove deletes the object
            _pWebSocket = nullptr;
        }
        _pWebServer->end();
        delete _pWebServer;
        _pWebServer = nullptr;
        _wasShutdown = true;

        flxLog_N("");
        flxSerial.textToYellow();
        flxLog_N("\tNOTE: To restart the Web Server, the system must be restarted");
        flxSerial.textToNormal();
    }
    shutdownMDNS();

    _loginTicks = 0;
    flxRemoveJobFromQueue(_jobCheckLogin);
}

//-------------------------------------------------------------------------
/**
 *
 * @brief      OnEvent handler for the Asynch web server.
 *
 * @param      server  The web socket to the server
 * @param      client  The web socket to client
 * @param[in]  type    The event type
 * @param      arg     The argument
 * @param      data    The data to check
 * @param[in]  len     The length of the data
 */
void sfeDLWebServer::onEventDerived(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg,
                                    uint8_t *data, size_t len)
{
    flxSendEvent(flxEvent::kOnSystemActivity);

    if (type == WS_EVT_CONNECT)
    {
        flxLog_D(F("%s: Web Socket Connected"), name());
    }
    else if (type == WS_EVT_DISCONNECT)
    {
        flxLog_D(F("%s: Web Socket Disconnect"));
        if (_dirRoot.isValid())
        {
            _dirRoot.close();
            _iCurrentFile = -1;
        }
    }
    else if (type == WS_EVT_DATA)
    {
        AwsFrameInfo *info = (AwsFrameInfo *)arg;

        if (info->final && info->index == 0 && info->len == len)
        {
            // the whole message is in a single frame and we got all of it's data
            // flxLog_E("ws[%s][%u] %s-message[%llu]: ", server->url(), client->id(),
            //          (info->opcode == WS_TEXT) ? "text" : "binary", info->len);

            StaticJsonDocument<100> jMSG;
            if (info->opcode == WS_TEXT)
            {
                data[len] = 0;
                deserializeJson(jMSG, data);
            }
            if (!jMSG.isNull() && jMSG["ty"].as<uint>() == 1)
            {
                DynamicJsonDocument jDoc(3000);

                int result = getFilesForPage(jMSG["pg"].as<uint>(), jDoc);
                // send response to client
                if (result > 0)
                {
                    std::string sBuffer;
                    serializeJson(jDoc, sBuffer);
                    client->text(sBuffer.c_str());
                }
                else
                    client->text("{\"count\":0}");
            }
            else if (!jMSG.isNull() && jMSG["ty"].as<uint>() == 2)
            {
                // Live subscribe/unsubscribe messages
                if (jMSG["action"].isNull())
                {
                    client->text("{\"status\":\"error\",\"msg\":\"no action\"}");
                }
                else
                {
                    const char *act = jMSG["action"].as<const char *>();
                    if (strcmp(act, "subscribe") == 0)
                    {
                        _liveClients++;
                        if (_liveClients == 1)
                        {
                            // start periodic live job
                            _jobLive.setup("live", 1000, this, &sfeDLWebServer::sendLiveData);
                            flxAddJobToQueue(_jobLive);
                        }
                        client->text("{\"status\":\"ok\"}");
                    }
                    else if (strcmp(act, "unsubscribe") == 0)
                    {
                        if (_liveClients > 0)
                            _liveClients--;
                        if (_liveClients == 0)
                        {
                            flxRemoveJobFromQueue(_jobLive);
                        }
                        client->text("{\"status\":\"ok\"}");
                    }
                    else
                        client->text("{\"status\":\"error\",\"msg\":\"unknown action\"}");
                }
            }
            // update activity...
            _loginTicks = millis();
        }
    }
}

//---------------------------------------------------------------------------------------

/**
 * @brief      used to reset the current file position to point 0 - start
 *
 * @return     true on success, false on failure
 */
bool sfeDLWebServer::resetFilePosition(void)
{

    if (!_fileSystem)
        return false;

    // file already open?
    if (_dirRoot)
        _dirRoot.close();

    // reset our point -- which is the end of the current block, which is block 0
    _iCurrentFile = -1;
    _dirRoot = _fileSystem->open("/", flxIFileSystem::kFileRead, false);

    if (!_dirRoot)
    {
        flxLog_E("%d: Error opening file system", name());
        return false;
    }

    if (!_dirRoot.isDirectory())
    {
        flxLog_E("%d: Filesystem root not a directory?", name());
        return false;
    }
    return true;
}

//---------------------------------------------------------------------------------------

/**
 * @brief      Gets the files for page.
 *
 * @param[in]  nPage  The page
 * @param      jDoc   The JSON document
 *
 * @return     The number of items loaded
 */
int sfeDLWebServer::getFilesForPage(int nPage, DynamicJsonDocument &jDoc)
{
    // set parameters in our response doc.
    jDoc["count"] = 0;
    jDoc["page"] = nPage;
    if (!_fileSystem)
    {
        flxLog_E(F("No filesystem available."));
        return 0;
    }

    // files listing is forward only, so we keep track of a current open file and
    // file position. If the requested page is less than the current position, we
    // need to reset the position to the start of the file.

    int blockEnd = (nPage * kWebServerFilesPerPage) - 1;

    if (blockEnd < _iCurrentFile || !_dirRoot)
    {
        if (!resetFilePosition())
            return 0;
    }

    flxFSFile nextFile;

    // do we need to skip ahead to the point to start pulling files from?
    while (_iCurrentFile < blockEnd)
    {
        nextFile = _dirRoot.openNextFile();

        // have we run out of files? - this should be rare - no files on system, 1st page...
        if (!nextFile.isValid())
            return 0;

        // Log file
        if (validFileName(nextFile.name()))
            _iCurrentFile++; // increment over the file.

        nextFile.close();
    }

    // okay, the "next file position" should be at the start of the requested file block.
    // Let's grab our files.
    int nFound = 0;

    char szBuffer[32];
    time_t tWrite;

    JsonArray jaData = jDoc.createNestedArray("files");
    JsonObject jEntry;

    while (nFound < kWebServerFilesPerPage)
    {

        // grab *valid* files until the block is full, or we run out of files.
        nextFile = _dirRoot.openNextFile();

        // empty name == done
        if (!nextFile.isValid())
            break;

        if (!validFileName(nextFile.name()))
        {
            nextFile.close();
            continue;
        }
        // we have a valid file -- inc position
        _iCurrentFile++;

        // move our file pointer up
        tWrite = nextFile.getLastWrite();
        flx_utils::timestampISO8601(tWrite, szBuffer, sizeof(szBuffer), false);

        jEntry = jaData.createNestedObject();

        // char * cast - so JSON copies string ...
        jEntry["name"] = (char *)nextFile.name();
        flx_utils::formatByteString(nextFile.size(), 1, szBuffer, sizeof(szBuffer));
        jEntry["size"] = szBuffer;
        tWrite = nextFile.getLastWrite();
        flx_utils::timestampISO8601(tWrite, szBuffer, sizeof(szBuffer), false);
        jEntry["time"] = szBuffer;

        nextFile.close();
        nFound++;
    }

    jDoc["count"] = nFound;
    return nFound;
}
//-------------------------------------------------------------------

/**
 * @brief      Starts the mDNS service on the device
 *
 * @return     True on success
 */
bool sfeDLWebServer::startMDNS(void)
{
    if (!mDNSEnabled() || !_isEnabled || !_pWebServer)
        return false;

    if (_mdnsRunning)
        return true;

    // make sure we have a name for the service --
    if (_mdnsName.length() == 0)
        setupMDNSDefaultName();

    if (MDNS.begin(&_mdnsName[0]))
    {
        _mdnsRunning = MDNS.addService("http", "tcp", 80);
        if (!_mdnsRunning)
            MDNS.end();
    }

    if (!_mdnsRunning)
        flxLog_E("Error starting MDNS service: %s", _mdnsName.c_str());
    else
    {
        flxLog_I_(F("mDNS service started - server name: "));
        flxSerial.textToWhite();
        flxLog_N(F("%s.local"), _mdnsName.c_str());
        flxSerial.textToNormal();
    }

    return _mdnsRunning;
}

//-------------------------------------------------------------------

/**
 * @brief      shutdown the mDNS service if it's running
 */
void sfeDLWebServer::shutdownMDNS(void)
{
    if (!_mdnsRunning)
        return;

    MDNS.end();
    _mdnsRunning = false;
    flxLog_I(F("mDNS service shutdown"));
}

//-------------------------------------------------------------------

/**
 * @brief      Sets a default name for the mDSN service
 */
void sfeDLWebServer::setupMDNSDefaultName(void)
{
    // make up a name
    const char *pID = flux.deviceId();
    size_t id_len = strlen(pID);
    char szBuffer[48];
    snprintf(szBuffer, sizeof(szBuffer), "%s%s", kDefaultMDNSServiceName, (pID ? (pID + id_len - 5) : "1"));
    mDNSName = szBuffer;
}

//-------------------------------------------------------------------
// MDNS Enabled Property setter/getters
void sfeDLWebServer::set_isMDNSEnabled(bool bEnabled)
{
    // Any changes?
    if (_isMDNSEnabled == bEnabled)
        return;

    _isMDNSEnabled = bEnabled;

    // if the service isn't running or enabled, move on
    if (!_pWebServer || !_isEnabled)
        return;

    // was mDNS disabled?
    if (!_isMDNSEnabled)
        shutdownMDNS();
    else
        startMDNS();
}

//----------------------------------------------------------------
bool sfeDLWebServer::get_isMDNSEnabled(void)
{
    return _isMDNSEnabled;
}

// Enabled Property setter/getters
void sfeDLWebServer::set_MDNSName(std::string sName)
{
    _mdnsName = sName;
}

//----------------------------------------------------------------
std::string sfeDLWebServer::get_MDNSName(void)
{
    if (_mdnsName.length() == 0)
        setupMDNSDefaultName();

    return _mdnsName;
}

//----------------------------------------------------------------

/**
 * @brief      checkLogin() - Job/Timer calling
 *
 * @return     use this to check for logout
 */

void sfeDLWebServer::checkLogin()
{
    // Are we checking auth and if so, did the timeout for inactivity expire?
    if (_loginTicks > 0 && millis() - _loginTicks > kWebServerLogoutInactivity)
    {
        // Okay, we need to do an auth check next time the site is hit. flag this
        _bDoLogout = true;
        _loginTicks = 0;
    }
}