#include "McpServer.h"

//==============================================================================
// 工具表（name / 中文 description / JSON Schema）。纯静态数据；执行在 MainComponent。
static juce::var buildToolsArray()
{
    auto mk = [] (const char* name, const char* desc, const char* schemaJson)
    {
        juce::DynamicObject::Ptr o (new juce::DynamicObject());
        o->setProperty ("name", juce::String (name));
        o->setProperty ("description", juce::String::fromUTF8 (desc));
        juce::var schema;
        if (juce::JSON::parse (juce::String::fromUTF8 (schemaJson), schema).wasOk())
            o->setProperty ("inputSchema", schema);
        return juce::var (o.get());
    };

    juce::Array<juce::var> t;
    const auto emptySchema = R"json({"type":"object","properties":{}})json";

    t.add (mk ("get_state",
        "获取应用完整状态快照：音频（路径/采样率/时长）、词表数量、选区（词区间与精确时间）、"
        "已应用效果段 moments、6 个插件槽、电平/声像、播放与循环、搜索命中、busy/识别进度、"
        "pluginsScanning、识别档位、声卡（类型/设备/采样率/缓冲）、工程路径、状态栏文字。"
        "所有长任务（asr / export / scan_plugins）都是触发即回，靠本工具轮询进展。",
        emptySchema));
    t.add (mk ("screenshot",
        "截取主窗口画面，PNG 编码、Base64 返回。用于确认界面状态。",
        emptySchema));

    t.add (mk ("load_audio",
        "导入音频文件（WAV/FLAC 等），导入后清空旧词表与选区。词级时间戳需再调 load_words 或 asr。",
        R"json({"type":"object","properties":{"path":{"type":"string","description":"音频文件绝对路径"}},"required":["path"]})json"));
    t.add (mk ("load_words",
        "加载词级时间戳 JSON：{\"words\":[{\"word\":\"词\",\"start\":秒,\"end\":秒}...],\"text\":\"整句\"}。",
        R"json({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})json"));
    t.add (mk ("asr",
        "用本地千问 ASR（CrispASR）识别当前音频，产出词级时间戳。触发即回 {started:true}，"
        "轮询 get_state 的 busy/asr 直到 busy=false（成功词表会自动装载；失败见状态栏）。"
        "wav 可选：先导入该文件再识别。hotwords 可选：识别上下文热词（只千问支持）。",
        R"json({"type":"object","properties":{"wav":{"type":"string","description":"可选：先导入的音频路径"},"hotwords":{"type":"string","description":"可选：热词/上下文"}}})json"));
    t.add (mk ("asr_cancel",
        "取消正在进行的识别/对齐任务（请脚本尽快停手）。",
        emptySchema));

    t.add (mk ("select",
        "按词下标选一段词（0 起，含两端），选完自动回载该段已记录的电平/声像与插件链。"
        "省略 last 表示只选一个词。选区是 apply_moment、试听与 set_level/set_pan 的作用对象。",
        R"json({"type":"object","properties":{"first":{"type":"integer"},"last":{"type":"integer"}},"required":["first"]})json"));
    t.add (mk ("set_caret",
        "把闪烁光标放到第 index 个词（0 起）并同步播放指针；若该词位于已应用效果段内，会自动回载该段的选区、插件链与电平/声像，否则清除选区。",
        R"json({"type":"object","properties":{"index":{"type":"integer"}},"required":["index"]})json"));
    t.add (mk ("set_selection_time",
        "按精确时间范围选区（秒）。与拖波形把手等价：停在任意时刻，不锁回词边界；"
        "词区间自动反推为命中范围。",
        R"json({"type":"object","properties":{"start":{"type":"number"},"end":{"type":"number"}},"required":["start","end"]})json"));
    t.add (mk ("search",
        "在识别文本里搜索（忽略空白与大小写），高亮全部命中并把光标+播放头放到第一处。返回命中数。",
        R"json({"type":"object","properties":{"text":{"type":"string"}},"required":["text"]})json"));
    t.add (mk ("search_step",
        "跳到下一个（dir=1，默认）或上一个（dir=-1）搜索命中。",
        R"json({"type":"object","properties":{"dir":{"type":"integer","description":"1=下一处，-1=上一处，默认 1"}}})json"));

    t.add (mk ("apply_moment",
        "把当前机架（6 槽插件链 + 电平/声像）应用到当前选区，生成一条已应用记录（moments 增加）。"
        "同段重复应用 = 更新该条。前置：有选区。",
        emptySchema));
    t.add (mk ("remove_moment",
        "移除当前选区（无选区时光标所在段）对应的已应用记录，并清空机架。",
        emptySchema));
    t.add (mk ("reset",
        "复位整份文档：清空选区与全部已应用记录、6 槽全空、电平/声像回中、断开工程关联。"
        "不弹确认框，立即执行。",
        emptySchema));
    t.add (mk ("set_level",
        "设置机架电平（dB，范围 -24..12）。作用对象是当前机架对应的段落，试听与导出立即生效。",
        R"json({"type":"object","properties":{"db":{"type":"number","minimum":-24,"maximum":12}},"required":["db"]})json"));
    t.add (mk ("set_pan",
        "设置机架声像（-1 最左 .. 0 居中 .. 1 最右，中心 0 dB balance 律）。",
        R"json({"type":"object","properties":{"pan":{"type":"number","minimum":-1,"maximum":1}},"required":["pan"]})json"));

    t.add (mk ("load_plugin",
        "给槽位加载插件：slot 为 1..6，name 与插件名做不区分大小写的子串匹配（多个命中取第一个）。"
        "槽里已有插件会先释放再装。识别到的是本机已扫描的 VST3；没扫过先调 scan_plugins。",
        R"json({"type":"object","properties":{"slot":{"type":"integer","minimum":1,"maximum":6},"name":{"type":"string"}},"required":["slot","name"]})json"));
    t.add (mk ("clear_slot",
        "清空指定插件槽（slot 1..6）。",
        R"json({"type":"object","properties":{"slot":{"type":"integer","minimum":1,"maximum":6}},"required":["slot"]})json"));
    t.add (mk ("set_bypass",
        "临时禁用（on=true）或恢复（on=false）某槽插件：参数保留，试听/应用/导出不算它。",
        R"json({"type":"object","properties":{"slot":{"type":"integer","minimum":1,"maximum":6},"on":{"type":"boolean"}},"required":["slot","on"]})json"));
    t.add (mk ("scan_plugins",
        "启动插件扫描（后台线程）：full=true 为全量重扫。触发即回，轮询 get_state.pluginsScanning 到 false。",
        R"json({"type":"object","properties":{"full":{"type":"boolean","description":"默认 false=增量"}}})json"));

    t.add (mk ("play_selection",
        "试听当前选区（带机架效果）。前置：有音频、有选区。",
        emptySchema));
    t.add (mk ("play_all",
        "从播放头起整段播放：已应用段落按时间轴逐段套各自效果链（与导出同律）。",
        emptySchema));
    t.add (mk ("stop",
        "停止播放（紫色循环武装段不因此解除，与界面一致）。",
        emptySchema));
    t.add (mk ("arm_loop",
        "循环播放第 momentIndex 条已应用段（0 起，装载该段插件链并从段首循环）；momentIndex=-1 解除循环武装。",
        R"json({"type":"object","properties":{"momentIndex":{"type":"integer"}},"required":["momentIndex"]})json"));

    t.add (mk ("save_project",
        "保存 .vmp 工程（词表+各段效果链+机架+音频引用）。path 省略时存到默认位置。",
        R"json({"type":"object","properties":{"path":{"type":"string"}}})json"));
    t.add (mk ("open_project",
        "打开 .vmp 工程（非交互，不弹窗）。音频按记录的原始路径或 .vmp 同目录同名找回；找不回时直接报错并保持原状态不变。",
        R"json({"type":"object","properties":{"path":{"type":"string"}},"required":["path"]})json"));
    t.add (mk ("export",
        "整轨离线渲染导出处理后 WAV。触发即回 {started:true}，轮询 get_state 的 busy=false 后核对文件。"
        "前置：已导入音频且至少一条已应用段。渲染期间界面按钮置灰。",
        R"json({"type":"object","properties":{"path":{"type":"string","description":"输出 WAV 绝对路径"}},"required":["path"]})json"));

    t.add (mk ("list_devices",
        "列出全部音频 API 类型（Windows Audio / DirectSound / ASIO…）与各自的设备名，附当前生效配置。",
        emptySchema));
    t.add (mk ("set_device",
        "更改输出设备：任一字段可省略（保持原值）。type 如 \"Windows Audio\"/\"ASIO\"；name 为设备名；"
        "sampleRate 如 48000；bufferSize 为样本数。ASIO 被别的宿主占用时会报 busy。成功即落盘记住。",
        R"json({"type":"object","properties":{"type":{"type":"string"},"name":{"type":"string"},"sampleRate":{"type":"number"},"bufferSize":{"type":"integer"}}})json"));
    t.add (mk ("set_tier",
        "切换识别档位（gpu=Q8_0 高音质需 ≥6GB 显存 / cpu=Q4_K）。GPU 档硬件不够直接报错、不弹窗。"
        "CPU-only 版恒为 cpu，调用返回固定值。",
        R"json({"type":"object","properties":{"tier":{"type":"string","enum":["gpu","cpu"]}},"required":["tier"]})json"));

    t.add (mk ("normalise_loudness",
        "逐窗响度拉平：把干声内部忽大忽小的段落分别朝目标 LUFS 拉近，波形同步刷新，导出/试听都带上。"
        "restore=true 恢复导入时的原始响度。前置：已 load_audio。targetLufs 默认 -16，rangeDb 默认 12。",
        R"json({"type":"object","properties":{"targetLufs":{"type":"number","description":"目标 LUFS，默认 -16"},"rangeDb":{"type":"number","description":"单段最大修正 ±dB，默认 12"},"restore":{"type":"boolean","description":"true=恢复原始响度"}}})json"));

    t.add (mk ("quit",
        "危险：关闭 VoxMoments（等价点窗口关闭按钮）。未保存的进度丢失，且应用不能由 MCP 重新拉起。",
        emptySchema));

    return t;
}

//==============================================================================
static juce::var makeError (int code, const juce::String& message)
{
    juce::DynamicObject::Ptr e (new juce::DynamicObject());
    e->setProperty ("code", code);
    e->setProperty ("message", message);
    return juce::var (e.get());
}

static juce::String rpcEnvelope (const juce::var& id, const juce::var* result, const juce::var* error)
{
    juce::DynamicObject::Ptr o (new juce::DynamicObject());
    o->setProperty ("jsonrpc", "2.0");
    o->setProperty ("id", id.isVoid() ? juce::var() : id);
    if (error != nullptr) o->setProperty ("error", *error);
    else if (result != nullptr) o->setProperty ("result", *result);
    else o->setProperty ("result", juce::var (new juce::DynamicObject()));
    return juce::JSON::toString (juce::var (o.get()), true);
}

int McpServer::timeoutForTool (const juce::String& tool)
{
    if (tool == "set_device")     return 60000;
    if (tool == "screenshot")     return 10000;
    if (tool == "load_audio"
     || tool == "open_project"
     || tool == "save_project"
     || tool == "load_plugin")    return 30000;
    return 15000;
}

McpServer::McpServer (int portIn)
    : juce::Thread ("VoxMomentsMcp"), port (portIn)
{
}

McpServer::~McpServer()
{
    // 先发退出信号 + 置 shuttingDown 并唤醒所有在途等待，杜绝新 Pending 在
    // abortPending() 与 stopThread() 之间溜进来导致消息线程死锁。
    signalThreadShouldExit();
    abortPending();
    listener.close();
    stopThread (4000);
}

bool McpServer::startListening()
{
    if (! listener.createListener (port, "127.0.0.1"))
        return false;
    startThread();
    return true;
}

void McpServer::abortPending()
{
    std::lock_guard<std::mutex> lk (pendingM);
    shuttingDown = true;
    for (auto& p : pending)
        if (p != nullptr) p->abort();
}

bool McpServer::registerPending (const std::shared_ptr<Pending>& p)
{
    std::lock_guard<std::mutex> lk (pendingM);
    if (shuttingDown)
    {
        if (p != nullptr) p->abort();
        return false;
    }
    pending.push_back (p);
    return true;
}

void McpServer::unregisterPending (const std::shared_ptr<Pending>& p)
{
    std::lock_guard<std::mutex> lk (pendingM);
    pending.erase (std::remove (pending.begin(), pending.end(), p), pending.end());
}

void McpServer::run()
{
    // 轮询 waitUntilReady：退出标志最迟 250ms 内生效，绝不在 accept 上挂死
    while (! threadShouldExit())
    {
        const int r = listener.waitUntilReady (true, 250);
        if (r < 0) break;
        if (r == 0) continue;
        if (threadShouldExit()) break;

        std::unique_ptr<juce::StreamingSocket> conn (listener.waitForNextConnection());
        if (conn == nullptr) continue;
        handleConnection (*conn);
        conn->close();
    }
}

//==============================================================================
// ---- 极简 HTTP/1.1 ----

static void writeAll (juce::StreamingSocket& s, const char* data, size_t len,
                      const juce::Thread* owner = nullptr)
{
    int waitedMs = 0;
    while (len > 0)
    {
        if (owner != nullptr && owner->threadShouldExit()) break;
        // 拆成 250ms 切片等待：既允许总计 5s 写超时，又能及时响应析构退出信号
        const int r = s.waitUntilReady (false, 250);
        if (r < 0) break;
        if (r == 0)
        {
            waitedMs += 250;
            if (waitedMs >= 5000) break;
            continue;
        }
        waitedMs = 0;
        const int w = s.write (data, static_cast<int> (len));
        if (w <= 0) break;
        data += w;
        len  -= static_cast<size_t> (w);
    }
}

static const char* statusText (int status)
{
    switch (status)
    {
        case 200: return "OK";
        case 202: return "Accepted";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 413: return "Payload Too Large";
        case 431: return "Request Header Fields Too Large";
        default:  return "Internal Server Error";
    }
}

static void sendResponse (juce::StreamingSocket& s, int status, const char* contentType,
                          const juce::String& body, const juce::Thread* owner = nullptr)
{
    const auto bodyUtf8 = body.toUTF8();
    const size_t bodyBytes = bodyUtf8.sizeInBytes() > 0 ? (bodyUtf8.sizeInBytes() - 1) : 0;

    juce::String head;
    head << "HTTP/1.1 " << status << ' ' << statusText (status) << "\r\n";
    if (contentType != nullptr)
        head << "Content-Type: " << contentType << "\r\n";
    head << "Content-Length: " << bodyBytes << "\r\n"
         << "Connection: close\r\n"
         << "Cache-Control: no-store\r\n\r\n";

    const auto headUtf8 = head.toUTF8();
    const size_t headBytes = headUtf8.sizeInBytes() > 0 ? (headUtf8.sizeInBytes() - 1) : 0;

    // 合并头与体为单次缓冲写入，避免分包触发本机 Nagle/Delayed-ACK
    juce::MemoryBlock packet (headBytes + bodyBytes);
    if (headBytes > 0) packet.copyFrom (headUtf8.getAddress(), 0, headBytes);
    if (bodyBytes > 0) packet.copyFrom (bodyUtf8.getAddress(), (int) headBytes, bodyBytes);
    writeAll (s, static_cast<const char*> (packet.getData()), packet.getSize(), owner);
}

static int findHeaderEnd (const std::string& m, int scanFrom = 3)
{
    const char* d = m.data();
    const int n = static_cast<int> (m.size());
    for (int i = juce::jmax (3, scanFrom); i < n; ++i)
        if (d[i] == '\n' && d[i - 1] == '\r' && d[i - 2] == '\n' && d[i - 3] == '\r')
            return i + 1;
    return -1;
}

void McpServer::handleConnection (juce::StreamingSocket& s)
{
    // StreamingSocket::read 的第三参是「阻塞读满」布尔：短包会直接挂死。
    // 所以超时交给 250ms 切片的 waitUntilReady，read 一律非阻塞，既保证总超时 2s 又能秒退。
    auto socketRead = [this, &s] (char* dst, int maxBytes, int totalTimeoutMs = 2000) -> int
    {
        int waited = 0;
        while (waited < totalTimeoutMs)
        {
            if (threadShouldExit()) return -1;
            const int slice = juce::jmin (250, totalTimeoutMs - waited);
            const int ready = s.waitUntilReady (true, slice);
            if (ready < 0) return -1;
            if (ready > 0) return s.read (dst, maxBytes, false);
            waited += slice;
        }
        return 0;
    };

    // 1) 头（上限 16KB）：先找 headerEnd 再判头长，避免合法请求头+体同包超过 16KB 误报 431
    std::string raw;
    raw.reserve (4096);
    char buf[4096];
    int headerEnd = -1;
    while (headerEnd < 0)
    {
        if (threadShouldExit()) return;
        const int n = socketRead (buf, (int) sizeof buf);
        if (n == 0) { sendResponse (s, 408, nullptr, {}, this); return; }
        if (n < 0)  return;
        const int prevSize = static_cast<int> (raw.size());
        raw.append (buf, static_cast<size_t> (n));
        headerEnd = findHeaderEnd (raw, prevSize - 3);
        if ((headerEnd < 0 && raw.size() > 16384) || headerEnd > 16384)
        {
            sendResponse (s, 431, nullptr, {}, this);
            return;
        }
    }

    const juce::String headerText = juce::String::fromUTF8 (raw.data(), headerEnd);

    // 2) 请求行 + 头字段
    juce::StringArray lines;
    lines.addLines (headerText);
    while (! lines.isEmpty() && lines[lines.size() - 1].isEmpty())
        lines.remove (lines.size() - 1);
    if (lines.isEmpty()) { sendResponse (s, 400, nullptr, {}, this); return; }

    const auto requestLine = juce::StringArray::fromTokens (lines[0], " \t", {});
    if (requestLine.size() < 2) { sendResponse (s, 400, nullptr, {}, this); return; }
    const juce::String method = requestLine[0].toUpperCase();

    auto getHeader = [&lines] (const juce::String& key) -> juce::String
    {
        for (int i = 1; i < lines.size(); ++i)
        {
            const int colon = lines[i].indexOfChar (':');
            if (colon <= 0) continue;
            if (lines[i].substring (0, colon).trim().equalsIgnoreCase (key))
                return lines[i].substring (colon + 1).trim();
        }
        return {};
    };

    // 3) 请求体（按 Content-Length 读满，上限 8MB）。
    //    必须在回任何错误响应之前把请求体吃干净：Windows 下 closesocket 时收缓冲里
    //    还有残留字节会发 RST，把已经写出去的响应一起打掉。
    const juce::String clHeader = getHeader ("Content-Length").trim();
    juce::int64 contentLength = 0;
    if (clHeader.isNotEmpty())
    {
        if (! clHeader.containsOnly ("0123456789") || clHeader.length() > 15)
        {
            sendResponse (s, 400, nullptr, juce::String::fromUTF8 ("无效的 Content-Length"), this);
            return;
        }
        contentLength = clHeader.getLargeIntValue();
    }

    auto readBody = [&] () -> bool
    {
        if (contentLength > 0 && contentLength <= 8 * 1024 * 1024)
            raw.reserve (static_cast<size_t> (headerEnd) + static_cast<size_t> (contentLength));
        while (static_cast<juce::int64> (raw.size()) - headerEnd < contentLength)
        {
            if (threadShouldExit()) return false;
            const int n = socketRead (buf, (int) sizeof buf);
            if (n == 0) { sendResponse (s, 408, nullptr, {}, this); return false; }
            if (n < 0)  { sendResponse (s, 400, nullptr, {}, this); return false; }
            raw.append (buf, static_cast<size_t> (n));
        }
        return true;
    };
    // 排水：错误响应前把 body 丢掉（不解析），上限挡住谎报超大 Content-Length 的请求。
    auto drainBody = [&] (juce::int64 bytes, int timeoutMs = 2000) -> void
    {
        juce::int64 have = (juce::int64) raw.size() - headerEnd;
        while (have < bytes)
        {
            const int n = socketRead (buf, (int) sizeof buf, timeoutMs);
            if (n <= 0) return;
            have += n;
        }
    };
    auto rejectWithDrain = [&] (juce::int64 drainCap, int status, const char* ct,
                                const juce::String& respBody, int drainTimeoutMs = 2000)
    {
        drainBody (drainCap, drainTimeoutMs);
        sendResponse (s, status, ct, respBody, this);
    };

    // 4) Origin 校验：存在就必须来自 localhost / 127.0.0.1 / [::1]，严禁 userinfo(@)、
    //    路径/查询串以及 `[::1].evil.com` 等前缀/后缀拼接绕过。
    const auto origin = getHeader ("Origin").toLowerCase().trim();
    if (origin.isNotEmpty())
    {
        bool okOrigin = false;
        const int schemeEnd = origin.indexOf ("://");
        if (schemeEnd > 0
            && (origin.substring (0, schemeEnd) == "http" || origin.substring (0, schemeEnd) == "https"))
        {
            const auto authority = origin.substring (schemeEnd + 3);
            if (! authority.containsAnyOf ("/?#@\\ \t\r\n"))
            {
                juce::String host, portPart;
                bool hasPort = false;
                if (authority.startsWithChar ('['))
                {
                    const int closeIdx = authority.indexOfChar (']');
                    if (closeIdx > 0)
                    {
                        host = authority.substring (0, closeIdx + 1);
                        const auto rest = authority.substring (closeIdx + 1);
                        if (rest.isEmpty())
                            okOrigin = (host == "[::1]");
                        else if (rest.startsWithChar (':'))
                        {
                            hasPort = true;
                            portPart = rest.substring (1);
                            okOrigin = (host == "[::1]");
                        }
                    }
                }
                else
                {
                    const int colon = authority.indexOfChar (':');
                    if (colon < 0)
                    {
                        host = authority;
                    }
                    else
                    {
                        host = authority.substring (0, colon);
                        hasPort = true;
                        portPart = authority.substring (colon + 1);
                    }
                    okOrigin = (host == "localhost" || host == "127.0.0.1");
                }
                if (okOrigin && hasPort)
                    okOrigin = portPart.isNotEmpty() && portPart.length() <= 5
                               && portPart.containsOnly ("0123456789");
            }
        }
        if (! okOrigin)
        {
            rejectWithDrain (juce::jmin (contentLength, (juce::int64) (8 * 1024 * 1024)),
                             403, nullptr, juce::String::fromUTF8 ("Origin 不允许"));
            return;
        }
    }

    // 5) 只收 POST（GET 及其它按规范回 405）
    if (method != "POST")
    {
        const auto err = makeError (-32600, "Only POST is accepted");
        rejectWithDrain (juce::jmin (contentLength, (juce::int64) (8 * 1024 * 1024)),
                         405, "application/json; charset=utf-8", rpcEnvelope ({}, nullptr, &err));
        return;
    }

    if (contentLength > 8 * 1024 * 1024)
    {
        rejectWithDrain (8 * 1024 * 1024, 413, nullptr, juce::String::fromUTF8 ("请求体过大"));
        return;
    }

    const auto te = getHeader ("Transfer-Encoding");
    if (te.isNotEmpty() && ! te.equalsIgnoreCase ("identity"))
    {
        rejectWithDrain (1024 * 1024, 400, nullptr, juce::String::fromUTF8 ("不支持分块编码传输"), 100);
        return;
    }

    // curl 等客户端对大 body 会先发 Expect: 100-continue 等许可；不回应它就白等 1s
    if (getHeader ("Expect").equalsIgnoreCase ("100-continue"))
        writeAll (s, "HTTP/1.1 100 Continue\r\n\r\n", 25, this);

    if (! readBody()) return;
    const int avail = juce::jmax (0, static_cast<int> (raw.size()) - headerEnd);
    const int bodyLen = clHeader.isNotEmpty() ? juce::jmin (static_cast<int> (contentLength), avail) : avail;
    const juce::String body = juce::String::fromUTF8 (raw.data() + headerEnd, bodyLen);

    // 6) JSON-RPC
    int status = 200;
    juce::String outBody;
    processRpc (body, status, outBody);
    sendResponse (s, status, status == 202 ? nullptr : "application/json; charset=utf-8", outBody, this);
}

void McpServer::processRpc (const juce::String& body, int& httpStatus, juce::String& outBody)
{
    juce::var parsed;
    if (! juce::JSON::parse (body, parsed).wasOk())
    {
        httpStatus = 400;
        const auto err = makeError (-32700, "Parse error: invalid JSON");
        outBody = rpcEnvelope ({}, nullptr, &err);
        return;
    }

    auto* obj = parsed.getDynamicObject();
    if (obj == nullptr)
    {
        httpStatus = 400;
        const auto err = makeError (-32600, "Invalid Request: expected a JSON-RPC object");
        outBody = rpcEnvelope ({}, nullptr, &err);
        return;
    }

    const juce::String method = obj->getProperty ("method").toString();
    const juce::var id = obj->hasProperty ("id") ? obj->getProperty ("id") : juce::var();
    const juce::var params = obj->hasProperty ("params") ? obj->getProperty ("params") : juce::var();

    // 通知：202 空 body
    if (method.startsWith ("notifications/") || id.isVoid())
    {
        httpStatus = 202;
        outBody = {};
        return;
    }

    if (method == "initialize")
    {
        const auto requested = params.getProperty ("protocolVersion", juce::var()).toString();
        juce::String negotiated = "2025-06-18";
        if (requested == "2025-06-18" || requested == "2025-03-26" || requested == "2024-11-05")
            negotiated = requested;

        juce::DynamicObject::Ptr caps (new juce::DynamicObject());
        juce::DynamicObject::Ptr toolsCap (new juce::DynamicObject());
        caps->setProperty ("tools", juce::var (toolsCap.get()));

        juce::DynamicObject::Ptr info (new juce::DynamicObject());
        info->setProperty ("name", "VoxMoments");
        info->setProperty ("version", "0.1.0");

        juce::DynamicObject::Ptr res (new juce::DynamicObject());
        res->setProperty ("protocolVersion", negotiated);
        res->setProperty ("capabilities", juce::var (caps.get()));
        res->setProperty ("serverInfo", juce::var (info.get()));
        res->setProperty ("instructions", juce::String::fromUTF8 (
            "VoxMoments 逐词音频效果处理宿主。典型流程：load_audio → asr（轮询 get_state）→ "
            "select → load_plugin → set_level → apply_moment → export（轮询 busy）→ save_project。"
            "长任务触发即回，一律用 get_state 轮询。"));

        const juce::var resV (res.get());
        outBody = rpcEnvelope (id, &resV, nullptr);
        httpStatus = 200;
        return;
    }

    if (method == "ping")
    {
        const juce::var resV (new juce::DynamicObject());
        outBody = rpcEnvelope (id, &resV, nullptr);
        httpStatus = 200;
        return;
    }

    if (method == "tools/list")
    {
        static const juce::var cachedTools = buildToolsArray();
        juce::DynamicObject::Ptr res (new juce::DynamicObject());
        res->setProperty ("tools", cachedTools);
        const juce::var resV (res.get());
        outBody = rpcEnvelope (id, &resV, nullptr);
        httpStatus = 200;
        return;
    }

    if (method == "tools/call")
    {
        const auto toolName = params.getProperty ("name", juce::var()).toString();
        const auto args = params.getProperty ("arguments", juce::var());

        if (toolName.isEmpty())
        {
            const auto err = makeError (-32602, "tools/call: missing params.name");
            outBody = rpcEnvelope (id, nullptr, &err);
            httpStatus = 200;
            return;
        }
        if (toolHandler == nullptr || executor == nullptr)
        {
            const auto err = makeError (-32603, "server not ready");
            outBody = rpcEnvelope (id, nullptr, &err);
            httpStatus = 200;
            return;
        }

        // 投到消息线程执行，socket 线程限时等待（超时/退出都会唤醒）
        auto p = std::make_shared<Pending>();
        p->tool = toolName;
        p->args = args;
        p->handler = toolHandler;
        if (! registerPending (p))
        {
            const auto err = makeError (-32603, "server shutting down");
            outBody = rpcEnvelope (id, nullptr, &err);
            httpStatus = 200;
            return;
        }

        const bool posted = [this, &p] { try { executor ([p] { p->run(); }); return true; } catch (...) { return false; } } ();
        if (! posted)
        {
            unregisterPending (p);
            const auto err = makeError (-32603, "failed to post tool to message thread");
            outBody = rpcEnvelope (id, nullptr, &err);
            httpStatus = 200;
            return;
        }

        juce::String text;
        bool isError = false;
        p->wait (timeoutForTool (toolName), text, isError);
        unregisterPending (p);

        juce::DynamicObject::Ptr item (new juce::DynamicObject());
        item->setProperty ("type", "text");
        item->setProperty ("text", text);
        juce::Array<juce::var> content;
        content.add (juce::var (item.get()));

        juce::DynamicObject::Ptr res (new juce::DynamicObject());
        res->setProperty ("content", content);
        res->setProperty ("isError", isError);
        const juce::var resV (res.get());
        outBody = rpcEnvelope (id, &resV, nullptr);
        httpStatus = 200;
        return;
    }

    const auto err = makeError (-32601, "Method not found: " + method);
    outBody = rpcEnvelope (id, nullptr, &err);
    httpStatus = 200;
}
