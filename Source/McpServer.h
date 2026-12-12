#pragma once

#include <JuceHeader.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

//==============================================================================
// 内嵌 MCP（Model Context Protocol）服务器：Streamable HTTP 传输的极简实现。
//
//   · 只监听 127.0.0.1（回环），POST JSON-RPC 2.0 到单端点（推荐 /mcp）；
//     无状态实现：不发 Mcp-Session-Id，通知类消息回 202。
//   · 单接受循环线程串行处理（本机单用户够用）：waitUntilReady 轮询退出标志，
//     避免 stopThread 卡在 accept 上（JUCE 9 没有 SocketListener）。
//   · 触碰应用状态的工具一律经 setExecutor 投到消息线程执行（MainComponent 用
//     SafePointer 兜底）；socket 线程只等结果，带超时与退出唤醒。反向绝不在
//     消息线程上等待 socket——JUCE 的 callSync 没有超时，不用它。
class McpServer : public juce::Thread
{
public:
    // 工具处理器：在消息线程执行（由 executor 保证）。isError 为真表示工具级错误
    // （MCP 语义的 isError:true），协议级错误不会走到这。
    using ToolHandler = std::function<juce::String (const juce::String& toolName,
                                                    const juce::var& args, bool& isError)>;
    // 把闭包投递到消息线程；MainComponent 提供（callAsync + SafePointer）。
    using Executor    = std::function<void (std::function<void()>)>;

    explicit McpServer (int portIn);
    ~McpServer() override;

    // 绑定端口（在消息线程调用）。false = 端口被占，调用方自行提示。
    bool startListening();
    // 关机第一步：唤醒所有还在等工具结果的 socket 线程，再 stopThread。
    void abortPending();

    void setToolHandler (ToolHandler h) { toolHandler = std::move (h); }
    void setExecutor    (Executor e)    { executor    = std::move (e); }

    // 各工具的等待上限（毫秒）：设备打开最慢，截图其次，其余走默认。
    static int timeoutForTool (const juce::String& tool);

private:
    // 一次 tools/call 的在途上下文：消息线程写结果，socket 线程限时等。
    // finished 标志统一「超时 / 退出 / 已取走」三种作废，作废后写方不再写。
    struct Pending
    {
        juce::String tool;
        juce::var args;
        ToolHandler handler;

        std::mutex m;
        std::condition_variable cv;
        bool ready = false, finished = false;
        juce::String result;
        bool isError = false;

        void run()  // 消息线程
        {
            // 若 socket 线程已超时或应用正在退出，跳过执行，避免迟到的副作用改动状态
            {
                std::lock_guard<std::mutex> lk (m);
                if (finished) return;
            }
            juce::String r;
            bool e = false;
            try
            {
                r = handler (tool, args, e);
            }
            catch (...)
            {
                r = juce::String::fromUTF8 ("工具执行抛出未捕获异常");
                e = true;
            }

            std::lock_guard<std::mutex> lk (m);
            if (! finished) { result = r; isError = e; ready = true; }
            cv.notify_all();
        }

        void abort()
        {
            std::lock_guard<std::mutex> lk (m);
            finished = true;
            cv.notify_all();
        }

        bool wait (int timeoutMs, juce::String& r, bool& e)  // socket 线程
        {
            std::unique_lock<std::mutex> lk (m);
            if (! cv.wait_for (lk, std::chrono::milliseconds (timeoutMs),
                                [&] { return ready || finished; }))
            {
                finished = true;
                r = juce::String::fromUTF8 ("工具执行超时，界面可能正忙，稍后用 get_state 查看进展");
                e = true;
                return false;
            }
            if (ready) { r = result; e = isError; finished = true; return true; }
            r = juce::String::fromUTF8 ("应用正在退出，工具未执行");
            e = true;
            return false;
        }
    };

    void run() override;
    void handleConnection (juce::StreamingSocket&);

    void processRpc (const juce::String& body, int& httpStatus, juce::String& outBody);

    bool registerPending (const std::shared_ptr<Pending>&);
    void unregisterPending (const std::shared_ptr<Pending>&);

    int port;
    juce::StreamingSocket listener;
    ToolHandler toolHandler;
    Executor executor;

    std::mutex pendingM;
    bool shuttingDown = false;
    std::vector<std::shared_ptr<Pending>> pending;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (McpServer)
};
