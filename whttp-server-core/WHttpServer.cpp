#include "WHttpServer.h"
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <cctype>
#include <iomanip>
#include <sstream>

WHttpServer::WHttpServer(mg_mgr *mgr)
{
    _mgr = mgr;
    if (!_mgr)
    {
        _mgr = new mg_mgr();
        mg_mgr_init(_mgr);
        _selfMgrFlag = true;
    }
}

WHttpServer::~WHttpServer()
{
    deleteAllTimerEvent();
    if (_httpServerConn)
    {
        _httpServerConn->fn = nullptr;
    }

    if (_httpsServerConn)
    {
        _httpsServerConn->fn = nullptr;
    }

    stop();
    if (_selfMgrFlag)
    {
        mg_mgr_free(_mgr);
        delete _mgr;
        _mgr = nullptr;
    }

    if (_selfThreadPoolFlag && _threadPool)
    {
        _threadPool->waitForDone(3000);
        delete _threadPool;
        _threadPool = nullptr;
    }
}

bool WHttpServer::init(int maxEventThreadNum, WThreadPool *threadPool)
{
    _threadPool = threadPool;
    if (!_threadPool)
    {
        _selfThreadPoolFlag = true;
        _threadPool = new WThreadPool();
    }
    _threadPool->setMaxThreadNum(maxEventThreadNum);

    return true;
}

bool WHttpServer::startHttp(int port, const string &ipStr)
{
    if (!_threadPool)
    {
        HLogw("WHttpServer::StartHttp do not init");
        return false;
    }

    if (_httpPort != -1)
    {
        HLogw("WHttpServer::StartHttp http server is already start port:%d", _httpPort);
        return false;
    }
    std::string listenUrl = formListenUrl("http", ipStr, port);
    _httpCbMsg.httpServer = this;
    _httpCbMsg.httpsFlag = false;
    _httpServerConn= mg_http_listen(_mgr, listenUrl.c_str(), WHttpServer::recvHttpRequestCallback, (void *)&_httpCbMsg);
    if (!_httpServerConn)
    {
        HLogw("WHttpServer::StartHttp http server start failed: %s", listenUrl.c_str());
        return false;
    }
    HLogi("WHttpServer::StartHttp http server start success: %s", listenUrl.c_str());
    _httpPort = port;
    return true;
}

bool WHttpServer::startHttps(int port, string certPath, string keyPath, const string &ipStr)
{
    if (!_threadPool)
    {
        HLogw("WHttpServer::StartHttps do not init");
        return false;
    }

    if (_httpsPort != -1)
    {
        HLogw("WHttpServer::StartHttps https server is already start port:%d", _httpsPort);
        return false;
    }
    _certPath = certPath;
    _keyPath = keyPath;
    std::string listenUrl = formListenUrl("https", ipStr, port);
    _httpsCbMsg.httpServer = this;
    _httpsCbMsg.httpsFlag = true;
    _httpsServerConn = mg_http_listen(_mgr, listenUrl.c_str(), WHttpServer::recvHttpRequestCallback, (void *)&_httpsCbMsg);
    if (!_httpsServerConn)
    {
        HLogw("WHttpServer::StartHttps https server start failed: %s", listenUrl.c_str());
        return false;
    }
    HLogi("WHttpServer::StartHttps https server start success: %s", listenUrl.c_str());
    _httpsPort = port;
    return true;
}

bool WHttpServer::stop()
{
    if (_httpPort == -1 && _httpsPort == -1)
    {
        return true;
    }

    _httpPort = -1;
    _httpsPort = -1;

    if (_httpServerConn)
    {
        _httpServerConn->is_closing = 1;
    }

    if (_httpsServerConn)
    {
        _httpsServerConn->is_closing = 1;
    }

    this_thread::sleep_for(chrono::milliseconds(100)); // make sure other thread know server closing
    reset();
    return true;
}

bool WHttpServer::run(int timeoutMs)
{
    if (_httpPort != -1 || _httpsPort != -1)
    {
        asyncCloseConnPoll();
        sendHttpMsgPoll();
    }

    loopEventPoll();
    mg_mgr_poll(_mgr, timeoutMs);
    return true;
}

bool WHttpServer::isRunning()
{
    return (_httpPort != -1 || _httpsPort != -1);
}

void WHttpServer::addHttpApi(const string &uri, HttpCbFun fun, int httpMethods)
{
    WHttpServerApiData httpApiData;
    httpApiData.httpCbFun = fun;
    httpApiData.httpMethods = httpMethods;
    _httpApiMap[uri] = httpApiData;
}

void WHttpServer::addChunkHttpApi(const string &uri, HttpCbFun fun, int httpMethods)
{
    WHttpServerApiData httpApiData;
    httpApiData.httpCbFun = fun;
    httpApiData.httpMethods = httpMethods;
    _chunkHttpApiMap[uri] = httpApiData;
}

void WHttpServer::setHttpFilter(HttpFilterFun filter)
{
    _httpFilterFun = filter;
}

void WHttpServer::forceCloseHttpConnection(shared_ptr<HttpReqMsg> httpMsg)
{
    mg_connection *conn = httpMsg->httpConnection;
    conn->is_closing = 1;
    conn->label[W_FD_STATUS_BIT] = HTTP_NORMAL_CLOSE;
}

void WHttpServer::closeHttpConnection(struct mg_connection *conn, bool isDirectClose)
{
    if (conn->label[W_FD_STATUS_BIT] == HTTP_NORMAL_CLOSE)
    {
        return;
    }

    if (isDirectClose)
    {
        conn->is_draining = 1;
    }

    conn->label[W_FD_STATUS_BIT] = HTTP_NORMAL_CLOSE; // isDirectClose为false时，在sendHttpMsgPoll置位is_draining
}

std::set<string> WHttpServer::getSupportMethods(int httpMethods)
{
    std::set<string> methodsSet;
    if (httpMethods & W_HTTP_GET)
    {
        methodsSet.insert("GET");
    }

    if (httpMethods & W_HTTP_GET)
    {
        methodsSet.insert("GET");
    }

    if (httpMethods & W_HTTP_POST)
    {
        methodsSet.insert("POST");
    }

    if (httpMethods & W_HTTP_PUT)
    {
        methodsSet.insert("PUT");
    }

    if (httpMethods & W_HTTP_DELETE)
    {
        methodsSet.insert("DELETE");
    }

    if (httpMethods & W_HTTP_HEAD)
    {
        methodsSet.insert("HEAD");
    }

    if (httpMethods & W_HTTP_OPTIONS)
    {
        methodsSet.insert("OPTIONS");
    }

    if (httpMethods & W_HTTP_PATCH)
    {
        methodsSet.insert("PATCH");
    }

    return methodsSet;
}

bool WHttpServer::handleStaticWebDir(shared_ptr<HttpReqMsg> httpMsg, WHttpStaticWebDir &webDir)
{
    string filePath = webDir.dirPath + urlDecode(httpMsg->uri, false);

    // 先判存在性：真不存在(ENOENT/ENOTDIR)时静默返回，交给下一个静态目录尝试。
    // 有权限问题的时候，access函数也可能非0值，这时不能静默返回，让下面的fopen将真正的错误打印出来
    if (access(filePath.c_str(), F_OK) != 0 && (errno == ENOENT || errno == ENOTDIR))
    {
        return false;
    }

    FILE *file = fopen(filePath.c_str(), "r");
    if (!file)
    {
        int err = errno;
        HLoge("WHttpServer::handleStaticWebDir can not open file:%s, errno:%d(%s)", filePath.c_str(), err, strerror(err));
        return false;
    }

    struct stat statbuf;
    stat(filePath.c_str(), &statbuf);
    int64_t fileSize = statbuf.st_size;
    stringstream sstream;

    if (httpMsg->method == "OPTIONS")
    {
        formStaticWebDirResHeader(sstream, httpMsg, webDir, filePath, 204);
        sstream << "Accept-Ranges: bytes\r\n";
        sstream << "\r\n"; // 空行表示http头部完成
        addSendMsgToQueue(httpMsg, sstream.str().c_str(), sstream.str().size());
    }
    else
    {
        if (httpMsg->headers.find("range") != httpMsg->headers.end())
        {
            string rangeStr = httpMsg->headers["range"];
            int64_t startByte = 0, endByte = 0;
            parseRangeStr(rangeStr, startByte, endByte, fileSize);
            int64_t contentLength = endByte - startByte + 1;
            contentLength = contentLength < 0 ? 0 : contentLength;
            if (contentLength < fileSize)
            {
                formStaticWebDirResHeader(sstream, httpMsg, webDir, filePath, 206);
            }
            else
            {
                formStaticWebDirResHeader(sstream, httpMsg, webDir, filePath, 200);
            }
            sstream << "Content-Range: bytes " << startByte << "-" << endByte << "/" << fileSize << "\r\n";
            sstream << "Accept-Ranges: bytes\r\n";
            sstream << "Content-Length: " << contentLength << "\r\n";
            sstream << "\r\n";
            addSendMsgToQueue(httpMsg, sstream.str().c_str(), sstream.str().size());
            if (httpMsg->method != "HEAD")
            {
                readStaticWebFile(httpMsg, file, contentLength, startByte);
            }
        }
        else
        {
            formStaticWebDirResHeader(sstream, httpMsg, webDir, filePath, 200);
            sstream << "Accept-Ranges: bytes\r\n"; // 即使是全部数据返回也要加上这个，这样ffmpeg写的播放器才能正常seek
            sstream << "Content-Length: " << fileSize << "\r\n";
            sstream << "\r\n";
            addSendMsgToQueue(httpMsg, sstream.str().c_str(), sstream.str().size());
            if (httpMsg->method != "HEAD")
            {
                readStaticWebFile(httpMsg, file, fileSize, 0);
            }
        }
    }

    fclose(file);
    return true;
}

void WHttpServer::formStaticWebDirResHeader(stringstream &sstream, shared_ptr<HttpReqMsg> &httpMsg, WHttpStaticWebDir &webDir,
                                            string &filePath, int code)
{
    sstream << "HTTP/1.1 "<< code << " " << mg_http_status_code_str(code) << "\r\n";
    sstream << "Content-Type: " << guess_content_type(filePath.c_str()) << "\r\n";
    sstream << "Cache-Control: no-store, no-cache" << "\r\n";
    sstream << "Expires: Thu, 01 Jan 1970 00:00:00 GMT" << "\r\n";
    map<string, string, WCaseCompare> &reqHeaders = httpMsg->headers;
    if (httpMsg->isKeepingAlive)
    {
        sstream << "Connection: " << "keep-alive" << "\r\n";
    }
    else if ((reqHeaders.find("connection") != reqHeaders.end()) && (reqHeaders["connection"] == "keep-alive"))
    {
        if (setKeepAlive(httpMsg))
        {
            sstream << "Connection: " << "keep-alive" << "\r\n";
        }
        else
        {
            sstream << "Connection: " << "close" << "\r\n";
        }
    }

    if (!webDir.header.empty())
    {
        sstream << webDir.header;
    }

    // 有下面的header会强制浏览器下载文件，而web static目录要求浏览器可以解析的文件直接显示，而文件名浏览器从url中直接提取
    // sstream << R"(Content-Disposition: attachment; filename=")" << encodedFileName << R"("; filename*=utf-8'')" << encodedFileName << "\r\n";
}

void WHttpServer::readStaticWebFile(shared_ptr<HttpReqMsg> httpMsg, FILE *file, int64_t contentSize, int64_t startByte)
{
    int64_t currentReadSize = 0;
    int64_t maxPerReadSize = 64*1024;
    int64_t perReadSize = contentSize > maxPerReadSize ? maxPerReadSize : contentSize;
    int64_t remainSize;

    uint64_t currentMs = 0;
    uint64_t lastWriteMs =  getSysTickCountInMilliseconds();
    fseek(file, startByte, SEEK_SET);
    while((remainSize = contentSize - currentReadSize) > 0 && isRunning())
    {
        if (isClientDisconnect(httpMsg))
        {
            HLogw("WHttpServer::readStaticWebFile http client close the connection actively");
            break;
        }

        // 为了防止发送队列里的数据太大，占用大量内存，当发送队列里面的数据达到一定量，先等待
        if (httpMsg->sendQueue->size() >= HTTP_SEND_QUEUE_SIZE)
        {
            currentMs = getSysTickCountInMilliseconds();
            if (currentMs - lastWriteMs > W_MAX_DOWNLOAD_PAUSE_TIME * 1000)
            {
                HLogi("WHttpServer::readStaticWebFile download file timeout %s", httpMsg->uri.c_str());
                forceCloseHttpConnection(httpMsg);
                return;
            }
            this_thread::sleep_for(chrono::milliseconds(2));
            continue;
        }

        shared_ptr<string> fileStr = shared_ptr<string>(new string());
        int64_t currentWantReadSize = remainSize > perReadSize ? perReadSize : remainSize;
        fileStr->resize(currentWantReadSize);
        int64_t readSize = (int64_t)fread((char *)fileStr->c_str(), 1, currentWantReadSize, file);
        currentReadSize += readSize;
        if (readSize <= 0)
        {
            HLogw("WHttpServer::readStaticWebFile read file error");
            break;
        }

        if (readSize != currentWantReadSize)
        {
            fileStr->resize(readSize);
        }

        addSendMsgToQueue(httpMsg, fileStr);
        lastWriteMs =  getSysTickCountInMilliseconds();
    }
}

void WHttpServer::parseRangeStr(string rangeStr, int64_t &startByte, int64_t &endByte, int64_t fileSize)
{
    startByte = 0;
    endByte = 0;
    size_t equalMarkIndex = rangeStr.find('=');
    size_t lineMarkIndex = rangeStr.find('-');
    if (equalMarkIndex == string::npos || lineMarkIndex == string::npos)
    {
        return;
    }
    startByte = str2ll(rangeStr.substr(equalMarkIndex + 1, lineMarkIndex - equalMarkIndex - 1));
    if (lineMarkIndex == rangeStr.size() - 1)
    {
        endByte = fileSize - 1;
    }
    else
    {
        endByte = str2ll(rangeStr.substr(lineMarkIndex + 1));
    }

    startByte = startByte < 0 ? 0 : startByte;
    endByte = (endByte > fileSize - 1) ? (fileSize - 1) : endByte;
}

void WHttpServer::reset()
{
    _currentKeepAliveNum = 0;
}

void WHttpServer::logHttpRequestMsg(mg_connection *conn, mg_http_message *httpCbData)
{
    // 注意message不一定是一次性接受完成的，httpCbData->message.len可能很大，但是真实可用的len实际上是conn->recv.len，但是接收没有完成的时候，至少是有MG_IO_SIZE大小的
    if (conn->recv.len < 2048)
    {
        HLogi("WHttpServer::logHttpRequestMsg %s request id:%ld, message: %s", conn->is_tls ? "https" : "http", conn->id, httpCbData->message.ptr);
    }
    else
    {
        char msg[2049] = {0};
        memcpy(msg, httpCbData->message.ptr, 2048);
        msg[2048] = '\0';
        HLogi("WHttpServer::logHttpRequestMsg %s request id:%ld, pre 2048 message: %s", conn->is_tls ? "https" : "http", conn->id, msg);
    }
}

void WHttpServer::handleHttpReplyWhenAbnormal(mg_connection *conn, int httpCode, string head, string body)
{
    shared_ptr<HttpReqMsg> httpMsg = nullptr;
    int64_t connId = (int64_t)conn->id;
    // if keep-alive fd, erase last http msg
    if (_workingMsgMap.find(connId) != _workingMsgMap.end())
    {
        httpMsg = _workingMsgMap[connId];
        if (httpMsg->isKeepingAlive)
        {
            releaseHttpReqMsg(_workingMsgMap[connId]);
            _workingMsgMap.erase(connId);
            httpMsg = parseHttpMsgWhenAbnormal(conn);
            httpMsg->isKeepingAlive = true;
            httpMsg->lastKeepAliveTime = getSysTickCountInMilliseconds(); // 先给初值，防止poll线程看到NOT_USE时时间仍为0而误判超时
            // _currentKeepAliveNum--; // 换到MG_EV_CLOSE回调中修改这个
        }
        else
        {
            // 这里考虑到上轮任务的线程可能还没有退出，所以用httpReplyJson，至于socket的关闭，依靠上一轮的释放就行，httpMsg也用上一轮的
            httpReplyJson(httpMsg, 400, "", formJsonBody(HTTP_NOT_KEEP_ALIVE, "do not support keep alive"));
            return;
        }
    }
    else
    {
        httpMsg = parseHttpMsgWhenAbnormal(conn);
    }

    _workingMsgMap[connId] = httpMsg;
    httpReplyJson(httpMsg, httpCode, head, body);
    closeHttpConnection(conn);
}

void WHttpServer::httpReplyJson(shared_ptr<HttpReqMsg> httpMsg, int httpCode, string head, string body)
{
    bool isHead = (httpMsg->method == "HEAD");
    stringstream sstream;
    sstream << "HTTP/1.1 " << httpCode << " " << mg_http_status_code_str(httpCode) << "\r\n";
    sstream << "Content-Type: application/json\r\n";
    sstream << "Cache-Control: no-store, no-cache" << "\r\n";
    sstream << "Expires: Thu, 01 Jan 1970 00:00:00 GMT" << "\r\n";
    // HEAD响应按HTTP约定只发响应头不带body：Content-Length保留为GET应返回的长度（与GET语义一致），
    // 强制Connection: close，避免客户端在keep-alive连接上等待不存在的body导致后续请求错位
    if (httpMsg->isKeepingAlive && !isHead)
    {
        sstream << "Connection: keep-alive\r\n";
    }
    else
    {
        sstream << "Connection: close\r\n";
    }

    if (!head.empty())
    {
        sstream << head;
    }
    sstream << "Content-Length: " << body.size() << "\r\n\r\n";
    if (!isHead)
    {
        sstream << body;
    }

    string data = sstream.str();
    addSendMsgToQueue(httpMsg, data.c_str(), data.size());
}

void WHttpServer::addSendMsgToQueue(shared_ptr<HttpReqMsg> httpMsg, const char *data, int len)
{
    shared_ptr<string> sendMsg = shared_ptr<string>(new string());
    sendMsg->resize(len);
    memcpy((char *)sendMsg->c_str(), data, len);
    bool res = httpMsg->sendQueue->enQueue(sendMsg);
    assert(res);
}

void WHttpServer::addSendMsgToQueue(shared_ptr<HttpReqMsg> httpMsg, shared_ptr<string> &sendMsg)
{
    bool res = httpMsg->sendQueue->enQueue(sendMsg);
    assert(res);
}

string WHttpServer::formJsonBody(int code, string message)
{
    stringstream sstream;
    sstream << "{";
    sstream << R"("code":)" << code << ",";
    sstream << R"("message":")" << message << R"(")";
    sstream << "}";
    return sstream.str();
}

bool WHttpServer::isClientDisconnect(shared_ptr<HttpReqMsg> httpMsg)
{
    return (httpMsg->httpConnection->label[W_CLIENT_CLOSE_BIT] == 1);
}

shared_ptr<string> WHttpServer::deQueueHttpChunk(shared_ptr<HttpReqMsg> httpMsg)
{
    shared_ptr<string> res = nullptr;
    httpMsg->chunkQueue->deQueue(res);
    return res;
}

bool WHttpServer::addStaticWebDir(const string &dir, const string &header)
{
    char tempDir[PATH_MAX];
    if (!realpath(dir.c_str(), tempDir))
    {
        HLoge("WHttpServer::addStaticWebDir the dir path is wrong: %s", dir.c_str());
        return false;
    }

    if (!mg_is_dir(tempDir))
    {
        HLoge("WHttpServer::addStaticWebDir is not dir: %s", dir.c_str());
        return false;
    }

    WHttpStaticWebDir staticDir;
    staticDir.dirPath = tempDir;
    staticDir.header = header;
    _staticDirVect.push_back(staticDir);
    return true;
}

uint64_t WHttpServer::addTimerEvent(unsigned long ms, WTimerEventFun timerEventFun, WTimerRunType runType)
{
    uint64_t timerId = _currentTimerId++;
    WTimerData *timerData = new WTimerData();
    timerData->timerFun = timerEventFun;
    timerData->timeId = timerId;
    timerData->runType = runType;
    timerData->httpServer = this;
    _timerEventMap[timerId] = timerData;
    mg_timer_init(&timerData->timer, ms, MG_TIMER_REPEAT, &WHttpServer::timerEventAdapter, (void *)timerData);
    return timerId;
}

bool WHttpServer::deleteTimerEvent(uint64_t timerEventId)
{
    if (_timerEventMap.find(timerEventId) == _timerEventMap.end())
    {
        return true;
    }

    WTimerData *timerData = _timerEventMap[timerEventId];
    mg_timer_free(&timerData->timer);
    _timerEventMap.erase(timerEventId);
    delete timerData;
    return true;
}

bool WHttpServer::deleteAllTimerEvent()
{
    for(auto it = _timerEventMap.begin(); it != _timerEventMap.end(); )
    {
        WTimerData *timerData = it->second;
        mg_timer_free(&timerData->timer);
        delete timerData;
        it = _timerEventMap.erase(it);
    }

    return true;
}

void WHttpServer::addNextLoopFun(WHttpNextLoopFun fun)
{
    _loopFunQueue.enQueue(fun);
}

bool WHttpServer::setKeepAlive(shared_ptr<HttpReqMsg> httpMsg)
{
    if (httpMsg->isKeepingAlive)
    {
        return true;
    }

    if (_currentKeepAliveNum < MAX_KEEP_ALIVE_NUM)
    {
        _currentKeepAliveNum++;
        httpMsg->isKeepingAlive = true;
        httpMsg->lastKeepAliveTime = getSysTickCountInMilliseconds();
        return true;
    }
    else
    {
        HLogw("WHttpServer::setKeepAlive reach the max num");
        return false;
    }
}

void WHttpServer::recvHttpRequest(mg_connection *conn, int msgType, void *msgData, void *cbData)
{
    if (_httpPort == -1 && _httpsPort == -1)
    {
        return;
    }

    WHttpServerCbMsg *cbMsg = (WHttpServerCbMsg *)cbData;
    int64_t connId = (int64_t)conn->id;
    if (msgType == MG_EV_ACCEPT)
    {
        // 连接建立起就把释放权收归本封装：置位后mongoose的poll永远不会对它走close_conn，关闭时只回调
        // 一次MG_EV_CLOSE交给应用收尾。否则"关闭时recv里还有残留请求、协议层在同一个回调里把它派发给
        // worker"的场景下，mongoose会在回调返回后立刻free，让_clientSelfCloseMap和worker持有的conn
        // 指针悬垂（UAF/重复释放）。这条连接的收尾见MG_EV_CLOSE分支
        conn->label[W_EXTERNAL_CLOSE_BIT] = 1;

        if (cbMsg->httpsFlag)
        {
            struct mg_tls_opts opts;
            opts.ca = nullptr;
            opts.cert = _certPath.c_str();
            opts.certkey = _keyPath.c_str();
            opts.ciphers = nullptr;
            opts.srvname.ptr = nullptr;
            opts.srvname.len = 0;
            HLogi("WHttpServer::recvHttpRequest https connect come id:%ld", conn->id);
            mg_tls_init(conn, &opts);
        }
    }
    else if (msgType == MG_EV_HTTP_MSG)
    {
        struct mg_http_message *httpCbData = (struct mg_http_message *) msgData;
        if (isValidHttpChunk(httpCbData))
        {
            return;
        }

        logHttpRequestMsg(conn, httpCbData);
        if (httpCbData->head.len > HTTP_MAX_HEAD_SIZE)
        {
            handleHttpReplyWhenAbnormal(conn, 400, "", formJsonBody(HTTP_BEYOND_HEAD_SIZE, "head size beyond 2M"));
            // mg_http_reply(conn, 400, "", formJsonBody(HTTP_BEYOND_HEAD_SIZE, "head size beyond 2M").c_str());
            // closeHttpConnection(conn, true);
            return;
        }

        WHttpServerApiData cbApiData;
        if (!findHttpCbFun(httpCbData, cbApiData))
        {
            if ((mg_vcasecmp(&(httpCbData->method), "GET") != 0) && (mg_vcasecmp(&(httpCbData->method), "HEAD") != 0)
                && (mg_vcasecmp(&(httpCbData->method), "OPTIONS") != 0))
            {
                handleHttpReplyWhenAbnormal(conn, 400, "", formJsonBody(HTTP_UNKNOWN_REQUEST, "unknown request"));
                return;
            }
            else
            {
                cbApiData.findStaticFileFlag = true;
            }
        }

        shared_ptr<HttpReqMsg> httpMsg = nullptr;
        // if keep-alive fd, erase last http msg
        if (_workingMsgMap.find(connId) != _workingMsgMap.end())
        {
            httpMsg = _workingMsgMap[connId];
            if (httpMsg->isKeepingAlive)
            {
                releaseHttpReqMsg(_workingMsgMap[connId]);
                _workingMsgMap.erase(connId);
                httpMsg = parseHttpMsg(conn, httpCbData);
                httpMsg->isKeepingAlive = true;
                httpMsg->lastKeepAliveTime = getSysTickCountInMilliseconds();
            }
            else
            {
                // 这里考虑到上轮任务的线程可能还没有退出，所以用httpReplyJson，至于socket的关闭，依靠上一轮的释放就行，httpMsg也用上一轮的
                httpReplyJson(httpMsg, 400, "", formJsonBody(HTTP_NOT_KEEP_ALIVE, "do not support keep alive"));
                return;
            }
        }
        else
        {
            httpMsg = parseHttpMsg(conn, httpCbData);
        }
        _workingMsgMap[connId] = httpMsg;
        _threadPool->concurrentRun(&WHttpServer::handleHttpMsg, this, std::ref(_workingMsgMap[connId]), cbApiData);
    }
    else if (msgType == MG_EV_HTTP_CHUNK)
    {
        struct mg_http_message *httpCbData = (struct mg_http_message *) msgData;
        WHttpServerApiData chunkCbApiData;
        if (!findChunkHttpCbFun(httpCbData, chunkCbApiData))
        {
            return;
        }

        if (httpCbData->head.len > HTTP_MAX_HEAD_SIZE)
        {
            handleHttpReplyWhenAbnormal(conn, 400, "", formJsonBody(HTTP_BEYOND_HEAD_SIZE, "head size beyond 2M"));
            return;
        }

        if (_workingMsgMap.find(connId) == _workingMsgMap.end())
        {
            logHttpRequestMsg(conn, httpCbData);
            shared_ptr<HttpReqMsg> httpMsg = parseHttpMsg(conn, httpCbData, true);
            _workingMsgMap[connId] = httpMsg;
            _threadPool->concurrentRun(&WHttpServer::handleChunkHttpMsg, this, std::ref(_workingMsgMap[connId]), chunkCbApiData);
        }
        else
        {
            shared_ptr<HttpReqMsg> httpMsg = _workingMsgMap[connId];
            enQueueHttpChunk(httpMsg, httpCbData);
        }
    }
    else if (msgType == MG_EV_CLOSE)
    {
        HLogi("WHttpServer::RecvHttpRequest http disconnect id:%ld", conn->id);
        if (conn->label[W_VALID_CONNECT_BIT] != 1)
        {
            // 请求还没被解析连接就关闭了（客户端连上就断、或请求只发了一半）。这条连接从accept起就归
            // 本封装释放（见MG_EV_ACCEPT置的W_EXTERNAL_CLOSE_BIT），mongoose不会回收它，必须在这里自己
            // 收尾，否则连接和fd都会漏掉。
            // 走到这里说明这条连接从没解析过请求，两个map里都不可能有它的条目，无需清理
            w_close_conn(conn);
            return;
        }

        shared_ptr<HttpReqMsg> httpReqMsg = _workingMsgMap[connId];
        if (conn->label[W_FD_STATUS_BIT] == HTTP_NORMAL_CLOSE)
        {
            if (httpReqMsg->isKeepingAlive)
            {
                _currentKeepAliveNum--;
            }

            // 不必erase _clientSelfCloseMap：条目只能由下面push分支（status非NORMAL_CLOSE）产生，而
            // mongoose对同一条连接只会派发一次MG_EV_CLOSE，两个分支互斥，这里不可能已有条目
            w_close_conn(conn);
            releaseHttpReqMsg(httpReqMsg);
            _workingMsgMap.erase(connId);
            return;
        }

        conn->label[W_CLIENT_CLOSE_BIT] = 1;
        _clientSelfCloseMap[connId] = conn;
    }
    else if (msgType == MG_EV_ERROR)
    {
        char *errorStr = (char *) msgData;
        HLoge("WHttpServer::RecvHttpRequest mongoose error:%s", errorStr);
    }
}

void WHttpServer::handleHttpMsg(shared_ptr<HttpReqMsg> &httpMsg, WHttpServerApiData httpCbData)
{
    if (httpCbData.findStaticFileFlag)
    {
        bool findFlag = false;
        for(int i = 0; i < (int)_staticDirVect.size(); i++)
        {
            if (handleStaticWebDir(httpMsg, _staticDirVect[i]))
            {
                findFlag = true;
                break;
            }
        }

        if (!findFlag)
        {
            httpReplyJson(httpMsg, 400, "", formJsonBody(HTTP_UNKNOWN_REQUEST, "unknown request").c_str());
        }
    }
    else
    {
        if (_httpFilterFun && !_httpFilterFun(httpMsg))
        {
            closeHttpConnection(httpMsg->httpConnection);
            return;
        }

        set<string> methods = getSupportMethods(httpCbData.httpMethods);
        if (methods.find(httpMsg->method) == methods.end())
        {
            HLogw("WHttpServer::handleHttpMsg wrong http method: %s, uri: %s", httpMsg->method.c_str(), httpMsg->uri.c_str());
            httpReplyJson(httpMsg, 405, "", formJsonBody(HTTP_UNKNOWN_REQUEST, "do not support this method"));
            closeHttpConnection(httpMsg->httpConnection);
            return;
        }
        httpCbData.httpCbFun(httpMsg);
    }

    if (httpMsg->isKeepingAlive)
    {
        httpMsg->lastKeepAliveTime = getSysTickCountInMilliseconds();
        httpMsg->httpConnection->label[W_FD_STATUS_BIT] = HTTP_NOT_USE; // 状态的变化放在最后一句
    }
    else
    {
        closeHttpConnection(httpMsg->httpConnection);
    }
}

void WHttpServer::handleChunkHttpMsg(shared_ptr<HttpReqMsg> &httpMsg, WHttpServerApiData chunkHttpCbData)
{
    if (_httpFilterFun && !_httpFilterFun(httpMsg))
    {
        closeHttpConnection(httpMsg->httpConnection);
        return;
    }

    set<string> methods = getSupportMethods(chunkHttpCbData.httpMethods);
    if (methods.find(httpMsg->method) == methods.end())
    {
        httpReplyJson(httpMsg, 405, "", formJsonBody(HTTP_UNKNOWN_REQUEST, "do not support this method"));
        closeHttpConnection(httpMsg->httpConnection);
        return;
    }

    chunkHttpCbData.httpCbFun(httpMsg);
    closeHttpConnection(httpMsg->httpConnection);
}

void WHttpServer::asyncCloseConnPoll()
{
    for (auto it = _clientSelfCloseMap.begin(); it != _clientSelfCloseMap.end();)
    {
        mg_connection *conn = it->second;
        if (conn->label[W_FD_STATUS_BIT] == HTTP_IN_USE)
        {
            ++it;
            continue;
        }

        HLogi("WHttpServer::asyncCloseConnPoll close conn id: %ld", conn->id);
        // connId 直接取 key：w_close_conn 内部会 memset 整个 conn，之后不能再读 conn->id
        int64_t connId = it->first;
        w_close_conn(conn);
        if (_workingMsgMap.find(connId) != _workingMsgMap.end())
        {
            if (_workingMsgMap[connId]->isKeepingAlive) // keep-alive时，若客户端主动断开，则也需要处理_currentKeepAliveNum值
            {
                _currentKeepAliveNum--;
            }
            releaseHttpReqMsg(_workingMsgMap[connId]);
            _workingMsgMap.erase(connId);
        }

        it = _clientSelfCloseMap.erase(it);
    }
}

void WHttpServer::sendHttpMsgPoll()
{
    _pollCount++;
    int64_t currentTime = -1;
    if (_pollCount % 1000 == 0)
    {
        currentTime = getSysTickCountInMilliseconds();
    }

    std::map<int64_t, shared_ptr<HttpReqMsg>>::iterator it;
    for (it = _workingMsgMap.begin(); it != _workingMsgMap.end(); it++)
    {
        shared_ptr<HttpReqMsg> httpMsg = it->second;
        mg_connection *conn = httpMsg->httpConnection;

        // identify if keep-alive timeout
        if (httpMsg->isKeepingAlive && (currentTime != -1) && (conn->label[W_FD_STATUS_BIT] == HTTP_NOT_USE))
        {
            if ((currentTime - httpMsg->lastKeepAliveTime > KEEP_ALIVE_TIME * 1000))
            {
                conn->label[W_FD_STATUS_BIT] = HTTP_NORMAL_CLOSE;
                // _currentKeepAliveNum--; // 换到在MG_EV_CLOSE回调中修改这个值
            }
        }

        while ((httpMsg->sendQueue->size() > 0) && (conn->send.len < SEND_BUF_SIZE_BOUNDARY))
        {
            shared_ptr<string> sendMsg = deQueueHttpSendMsg(httpMsg);
            assert(sendMsg.get());
            mg_send(conn, (const void *)sendMsg->c_str(), sendMsg->size());
        }

        if ((conn->label[W_FD_STATUS_BIT] == HTTP_NORMAL_CLOSE) && (httpMsg->sendQueue->size() == 0))
        {
            conn->is_draining = 1;
            // continue;
        }
    }
}

void WHttpServer::loopEventPoll()
{
    while(!_loopFunQueue.empty())
    {
        WHttpNextLoopFun loopFun;
        _loopFunQueue.deQueue(loopFun);
        loopFun();
    }
}

shared_ptr<string> WHttpServer::deQueueHttpSendMsg(shared_ptr<HttpReqMsg> httpMsg)
{
    shared_ptr<string> sendMsg = nullptr;
    httpMsg->sendQueue->deQueue(sendMsg);
    return sendMsg;
}

bool WHttpServer::findChunkHttpCbFun(mg_http_message *httpCbData, WHttpServerApiData &cbApiData)
{
    bool res = false;
    for (auto it = _chunkHttpApiMap.begin(); it != _chunkHttpApiMap.end(); it++)
    {
        if (httpCbData->uri.len < it->first.size())
        {
            continue;
        }
        size_t cmpSize = it->first.size();
        if (strncmp(it->first.c_str(), httpCbData->uri.ptr, cmpSize) == 0)
        {
            if (((it->first)[cmpSize - 1] == '/') || (httpCbData->uri.len == cmpSize) ||
                (httpCbData->uri.len > cmpSize && httpCbData->uri.ptr[cmpSize] == '/'))
            {
                cbApiData = it->second;
                res = true;
                break;
            }
        }
    }
    return res;
}

bool WHttpServer::isValidHttpChunk(mg_http_message *httpCbData)
{
    bool res = false;
    for (auto it = _chunkHttpApiMap.begin(); it != _chunkHttpApiMap.end(); it++)
    {
        if (httpCbData->uri.len < it->first.size())
        {
            continue;
        }
        size_t cmpSize = it->first.size();
        if (strncmp(it->first.c_str(), httpCbData->uri.ptr, cmpSize) == 0)
        {
            if (((it->first)[cmpSize - 1] == '/') || (httpCbData->uri.len == cmpSize) ||
                (httpCbData->uri.len > cmpSize && httpCbData->uri.ptr[cmpSize] == '/'))
            {
                res = true;
                break;
            }
        }
    }
    return res;
}

bool WHttpServer::findHttpCbFun(mg_http_message *httpCbData, WHttpServerApiData &cbApiData)
{
    bool res = false;
    for (auto it = _httpApiMap.begin(); it != _httpApiMap.end(); it++)
    {
        if (httpCbData->uri.len < it->first.size())
        {
            continue;
        }

        size_t cmpSize = it->first.size();
        if (strncmp(it->first.c_str(), httpCbData->uri.ptr, cmpSize) == 0)
        {
            if (((it->first)[cmpSize - 1] == '/') || (httpCbData->uri.len == cmpSize) ||
                (httpCbData->uri.len > cmpSize && httpCbData->uri.ptr[cmpSize] == '/'))
            {
                cbApiData = it->second;
                res = true;
                break;
            }
        }
    }
    return res;
}

shared_ptr<HttpReqMsg> WHttpServer::parseHttpMsg(mg_connection *conn, mg_http_message *httpCbData, bool chunkFlag)
{
    shared_ptr<HttpReqMsg> res = shared_ptr<HttpReqMsg>(new HttpReqMsg());
    res->httpConnection = conn;
    conn->label[W_VALID_CONNECT_BIT] = 1;
    conn->label[W_FD_STATUS_BIT] = HTTP_IN_USE;
    res->sendQueue = shared_ptr<HttpSendQueue>(new HttpSendQueue());

    res->method.resize(httpCbData->method.len);
    memcpy((char*)res->method.c_str(), httpCbData->method.ptr, httpCbData->method.len);
    toUpperString(res->method);

    res->uri.resize(httpCbData->uri.len);
    memcpy((char*)res->uri.c_str(), httpCbData->uri.ptr, httpCbData->uri.len);

    parseHttpQuery(httpCbData, res->querys);

    res->proto.resize(httpCbData->proto.len);
    memcpy((char*)res->proto.c_str(), httpCbData->proto.ptr, httpCbData->proto.len);

    for(int i = 0; i < MG_MAX_HTTP_HEADERS; i++)
    {
        if (httpCbData->headers[i].name.len == 0 || !httpCbData->headers[i].name.ptr)
        {
            break;
        }
        string name;
        string value;
        name.resize(httpCbData->headers[i].name.len);
        value.resize(httpCbData->headers[i].value.len);
        memcpy((char*)name.c_str(), httpCbData->headers[i].name.ptr, httpCbData->headers[i].name.len);
        memcpy((char*)value.c_str(), httpCbData->headers[i].value.ptr, httpCbData->headers[i].value.len);
        res->headers[name] = value;
        // std::cout << "show headers, " << name << ": " << value << endl;
    }

    if (res->headers.find("content-length") != res->headers.end())
    {
        res->totalBodySize = str2ll(res->headers["content-length"]);
    }
    else
    {
        HLogi("WHttpServer::ParseHttpMsg request id:%ld have no content-length", conn->id);
        res->totalBodySize = httpCbData->body.len;
    }

    if (chunkFlag)
    {
        res->chunkQueue = shared_ptr<HttpChunkQueue>(new HttpChunkQueue());
        shared_ptr<string> chunk = shared_ptr<string>(new string());
        chunk->resize(httpCbData->chunk.len);
        memcpy((char*)chunk->c_str(), httpCbData->chunk.ptr, httpCbData->chunk.len);
        conn->recv.len -= httpCbData->chunk.len;
        res->chunkQueue->enQueue(chunk);
        res->recvChunkSize += httpCbData->chunk.len;
        res->finishRecvChunk = (res->recvChunkSize >= res->totalBodySize);
    }
    else
    {
        res->body.resize(httpCbData->body.len);
        memcpy((char*)res->body.c_str(), httpCbData->body.ptr, httpCbData->body.len);
    }

    return res;
}

shared_ptr<HttpReqMsg> WHttpServer::parseHttpMsgWhenAbnormal(mg_connection *conn)
{
    shared_ptr<HttpReqMsg> res = shared_ptr<HttpReqMsg>(new HttpReqMsg());
    res->httpConnection = conn;
    conn->label[W_VALID_CONNECT_BIT] = 1;
    conn->label[W_FD_STATUS_BIT] = HTTP_IN_USE;
    res->sendQueue = shared_ptr<HttpSendQueue>(new HttpSendQueue());
    return res;
}

void WHttpServer::parseHttpQuery(mg_http_message *httpCbData, std::map<std::string, std::string> &queryMap)
{
    if (!httpCbData || (httpCbData->query.len == 0) || !httpCbData->query.ptr) {
        return;
    }

    // 直接使用原始指针和长度，避免中间字符串拼接
    const char* start = httpCbData->query.ptr;
    const char* end = start + httpCbData->query.len;
    const char* keyBegin = start;
    const char* valBegin = nullptr;

    for (const char* p = start; p < end; ++p) {
        if (*p == '=')
        {
            if (valBegin == nullptr) // 只处理第一个'='，忽略后续无效的'='
            {
                valBegin = p + 1;
            }
        }
        else if (*p == '&')
        {
            std::string key;
            std::string value;

            if (valBegin == nullptr) { // 没有'='的情况，视为key，value为空
                key = urlDecode(std::string(keyBegin, p - keyBegin));
            } else {
                key = urlDecode(std::string(keyBegin, valBegin - keyBegin - 1));
                value = urlDecode(std::string(valBegin, p - valBegin));
            }

            queryMap.emplace(std::move(key), std::move(value));

            // 重置指针，准备下一组键值对
            keyBegin = p + 1;
            valBegin = nullptr;
        }
    }

    // 处理最后一组键值对（循环结束后剩余的内容）
    if (keyBegin < end) {
        std::string key;
        std::string value;

        if (valBegin == nullptr) {
            key = urlDecode(std::string(keyBegin, end - keyBegin));
        } else {
            key = urlDecode(std::string(keyBegin, valBegin - keyBegin - 1));
            value = urlDecode(std::string(valBegin, end - valBegin));
        }

        queryMap.emplace(std::move(key), std::move(value));
    }
}

void WHttpServer::enQueueHttpChunk(shared_ptr<HttpReqMsg> httpMsg, mg_http_message *httpCbData)
{
    /*
     * 由于我对mongoose源码1571行左右的修改，导致最后进入MG_EV_HTTP_MSG时，也会额外触发MG_EV_HTTP_CHUNK，
     * 这次chunk.len为0，最好不要让上层感知这个，所以添加这个条件
     */
    if (httpCbData->chunk.len == 0)
    {
        return;
    }

    shared_ptr<string> chunk = shared_ptr<string>(new string());
    chunk->resize(httpCbData->chunk.len);
    memcpy((char*)chunk->c_str(), httpCbData->chunk.ptr, httpCbData->chunk.len);
    // mg_iobuf_delete(&httpMsg->httpConnection->recv, httpMsg->httpConnection->recv.len);
    httpMsg->httpConnection->recv.len -= httpCbData->chunk.len;
    bool res = httpMsg->chunkQueue->enQueue(chunk);
    assert(res);
    if (httpMsg->chunkQueue->size() > CHUNK_QUEUE_SIZE_BOUNDARY)
    {
        this_thread::sleep_for(chrono::milliseconds(1));
    }
    httpMsg->recvChunkSize += httpCbData->chunk.len;
    httpMsg->finishRecvChunk = (httpMsg->recvChunkSize >= httpMsg->totalBodySize);
}

void WHttpServer::releaseHttpReqMsg(shared_ptr<HttpReqMsg> httpMsg)
{
    while (httpMsg->chunkQueue.get() && httpMsg->chunkQueue->size() > 0)
    {
        shared_ptr<string> res = nullptr;
        httpMsg->chunkQueue->deQueue(res);
    }

    while (httpMsg->sendQueue.get() && httpMsg->sendQueue->size() > 0)
    {
        shared_ptr<string> res = nullptr;
        httpMsg->sendQueue->deQueue(res);
    }
}

void WHttpServer::toLowerString(string &str)
{
    for(int i = 0; i < (int)str.size(); i++)
    {
        str[i] = tolower(str[i]);
    }
}

void WHttpServer::toUpperString(string &str)
{
    for(int i = 0; i < (int)str.size(); i++)
    {
        str[i] = toupper(str[i]);
    }
}

int64_t WHttpServer::str2ll(const string &str, int64_t errValue)
{
    try {
        return std::stoll(str);
    } catch (const std::exception& e) {
        HLogw("WHttpServer::str2ll error: %s", e.what());
        return errValue;
    }
}

string WHttpServer::urlSafeToBase64(const string &urlSafe)
{
    std::string base64 = urlSafe;

    for (size_t i = 0; i < base64.size(); i++)
    {
        if (base64[i] == '-')
        {
            base64[i] = '+';
        }

        if (base64[i] == '_')
        {
            base64[i] = '/';
        }
    }

    // 恢复 '=' 填充
    size_t padding = base64.size() % 4;
    if (padding) {
        base64.append(4 - padding, '=');
    }

    return base64;
}

string WHttpServer::base64ToUrlSafe(const string &base64)
{
    std::string urlSafe = base64;

    size_t equalSignPos = 0;
    for (size_t i = 0; i < urlSafe.size(); i++)
    {
        if (urlSafe[i] == '+')
        {
            urlSafe[i] = '-';
        }

        if (urlSafe[i] == '/')
        {
            urlSafe[i] = '_';
        }

        if (urlSafe[i] == '=')
        {
            equalSignPos = i;
            break;
        }
    }

    // 移除或替换尾部的 '='
    if (equalSignPos > 0) {
        urlSafe.erase(equalSignPos);
    }

    return urlSafe;
}

string WHttpServer::urlDecode(const string &input, bool isQueryOrForm)
{
    std::string result;
    size_t i = 0;
    const size_t len = input.length();

    while (i < len) {
        if (input[i] == '%') {
            if (i + 2 >= len) {  // 检查是否有足够的字符进行解码
                return "";
            }

            // 解析两个十六进制字符
            int hex1 = hexToInt(input[i+1]);
            int hex2 = hexToInt(input[i+2]);
            if (hex1 == -1 || hex2 == -1) {
                return ""; // 无效的十六进制字符，解码失败
            }

            result += static_cast<char>((hex1 << 4) | hex2);
            i += 3; // 跳过%XX三个字符
        }
        else if (isQueryOrForm && input[i] == '+') { // 表单模式下，+号转为空格
            result += ' ';
            i++;
        }
        else { // 检查是否有足够的字符进行解码
            result += input[i];
            i++;
        }
    }

    return result;
}

string WHttpServer::urlEncode(const string &input, bool isQueryOrForm)
{
    std::ostringstream oss;
    oss << std::hex << std::uppercase;

    for (unsigned char c : input) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            oss << c;
        }
        else if (c == ' ') { // 空格处理：表单模式下转为+，否则转为%20
            oss << (isQueryOrForm ? "+" : "%20");
        }
        else {  // 其他字符按UTF-8字节编码为%XX
            oss << "%" << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }

    return oss.str();
}

int WHttpServer::hexToInt(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int64_t WHttpServer::getIntFromQuery(const map<string, string> &querys, const string &key, int64_t defaultValue)
{
    if (querys.find(key) != querys.end()) {
        std::string str = querys.at(key);

        try {
            return std::stoll(str);
        } catch (std::exception& e) {
            HLogw("WHttpServer::getIntFromQuery error");
            return defaultValue;
        }
    } else {
        return defaultValue;
    }
}

string WHttpServer::getStrFromQuery(const map<string, string> &querys, const string &key, const string &defaultValue)
{
    if (querys.find(key) != querys.end()) {
        return querys.at(key);
    } else {
        return defaultValue;
    }
}

void WHttpServer::recvHttpRequestCallback(mg_connection *conn, int msgType, void *msgData, void *cbData)
{
    WHttpServerCbMsg *cbMsg = (WHttpServerCbMsg *)cbData;
    cbMsg->httpServer->recvHttpRequest(conn, msgType, msgData, cbData);
}

string WHttpServer::formListenUrl(const string &scheme, const string &ipStr, int port)
{
    std::stringstream sstream;
    // ipv6 地址必须用 [] 包裹，否则 mongoose 解析 listen url 会失败
    if (ipStr.find(':') != string::npos)
    {
        sstream << scheme << "://[" << ipStr << "]:" << port;
    }
    else
    {
        sstream << scheme << "://" << ipStr << ":" << port;
    }
    return sstream.str();
}

uint64_t WHttpServer::getSysTickCountInMilliseconds()
{
    timespec time2;
    int ret = clock_gettime(CLOCK_MONOTONIC, &time2);

    if (ret != 0)
    {
        HLogw("get clock error!");
    }
    uint64_t result = ((uint64_t)time2.tv_sec) * 1000 + ((uint64_t)time2.tv_nsec) / 1000000;
    return result;
}

void WHttpServer::timerEventAdapter(void *ptr)
{
    WTimerData *timerData = static_cast<WTimerData *>(ptr);
    (timerData->timerFun)();
    if (timerData->runType == WTimerRunOnce)
    {
        WHttpNextLoopFun loopFun = std::bind(&WHttpServer::deleteTimerEvent, timerData->httpServer, timerData->timeId);
        timerData->httpServer->addNextLoopFun(loopFun);
    }
}
