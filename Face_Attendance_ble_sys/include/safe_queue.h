/**
 * @file safe_queue.h
 * @brief 线程安全队列模板（生产者-消费者模型）
 *
 * 实现原理：
 *   使用互斥锁（std::mutex）+ 条件变量（std::condition_variable）
 *   实现阻塞式的线程安全队列，适用于生产者-消费者模式。
 *
 * 背压机制：
 *   设置 maxSize 后，当队列满时生产者（push）会等待或丢弃旧帧。
 *   对于视频帧场景，选择丢弃旧帧（策略：FIFO + 满则丢最旧）。
 *
 * 使用示例：
 *   SafeQueue<FrameData> frameQueue(4); // 最多缓冲4帧
 *   frameQueue.push(frameData);         // 采集线程推送
 *   FrameData f;
 *   frameQueue.pop(f);                  // 推理线程阻塞等待
 */

#pragma once

#include <queue>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <stdexcept>

/**
 * @brief 线程安全队列模板类
 *
 * @tparam T 队列元素类型，需支持移动语义（move constructible）
 */
template<typename T>
class SafeQueue {
public:
    /**
     * @brief 构造函数
     * @param maxSize 队列最大容量，0 表示无限制
     *
     * 对于视频帧等实时性要求高的数据，建议设置较小的 maxSize（4~8）。
     * 队列满时 push 会丢弃最旧的数据，确保推理/编码始终处理最新帧。
     */
    explicit SafeQueue(size_t maxSize = 0)
        : m_maxSize(maxSize), m_shutdown(false) {}

    /// 禁止拷贝（含有 mutex，不可拷贝）
    SafeQueue(const SafeQueue&) = delete;
    SafeQueue& operator=(const SafeQueue&) = delete;

    /**
     * @brief 向队列推送一个元素（线程安全）
     *
     * 若队列已满（达到 maxSize）：
     *   - 丢弃队列头部最旧的元素（drop oldest）
     *   - 推送新元素到队尾
     *
     * 此策略适合视频流处理：宁可丢弃老帧，也要处理最新帧。
     *
     * @param item 待推送的元素（完美转发，支持右值）
     * @return true 成功推送，false 队列已关闭
     */
    bool push(T&& item) {
        std::unique_lock<std::mutex> lock(m_mutex);

        if (m_shutdown) {
            return false;
        }

        // 背压控制：队列满时，丢弃最旧的元素（适合视频流）
        if (m_maxSize > 0 && m_queue.size() >= m_maxSize) {
            m_queue.pop();  // 丢弃最旧帧
            m_droppedCount++;
        }

        m_queue.push(std::move(item));
        lock.unlock();
        m_cond.notify_one();  // 通知等待中的消费者
        return true;
    }

    /**
     * @brief 拷贝版本的 push（适用于非移动类型）
     */
    bool push(const T& item) {
        T copy = item;
        return push(std::move(copy));
    }

    /**
     * @brief 阻塞弹出一个元素（线程安全）
     *
     * 若队列为空，调用线程将阻塞直到：
     *   1. 有新元素被 push 进来，或
     *   2. 队列被 shutdown()
     *
     * @param[out] item 弹出的元素（通过移动赋值）
     * @return true 成功弹出，false 队列已关闭且为空
     */
    bool pop(T& item) {
        std::unique_lock<std::mutex> lock(m_mutex);

        // 等待条件：队列非空 或 已关闭
        m_cond.wait(lock, [this] {
            return !m_queue.empty() || m_shutdown;
        });

        if (m_queue.empty()) {
            // 队列已关闭且为空，通知消费者退出
            return false;
        }

        item = std::move(m_queue.front());
        m_queue.pop();
        return true;
    }

    /**
     * @brief 带超时的弹出操作
     *
     * @param[out] item     弹出的元素
     * @param      timeoutMs 超时时间（毫秒），0 表示非阻塞
     * @return true 成功弹出，false 超时或已关闭
     */
    bool popTimeout(T& item, int timeoutMs) {
        std::unique_lock<std::mutex> lock(m_mutex);

        bool ready = m_cond.wait_for(
            lock,
            std::chrono::milliseconds(timeoutMs),
            [this] { return !m_queue.empty() || m_shutdown; }
        );

        if (!ready || m_queue.empty()) {
            return false;
        }

        item = std::move(m_queue.front());
        m_queue.pop();
        return true;
    }

    /**
     * @brief 非阻塞尝试弹出
     *
     * @param[out] item 弹出的元素
     * @return true 成功弹出，false 队列为空
     */
    bool tryPop(T& item) {
        std::lock_guard<std::mutex> lock(m_mutex);

        if (m_queue.empty()) {
            return false;
        }

        item = std::move(m_queue.front());
        m_queue.pop();
        return true;
    }

    /**
     * @brief 关闭队列，唤醒所有等待的线程
     *
     * 调用后：
     *   - 所有阻塞在 pop() 的线程会被唤醒并返回 false
     *   - 后续的 push() 调用返回 false
     *
     * 通常在程序退出时调用，配合 g_running=false 使用。
     */
    void shutdown() {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_shutdown = true;
        }
        // 唤醒所有等待线程（pop 等待者）
        m_cond.notify_all();
    }

    /**
     * @brief 清空队列中所有元素
     */
    void clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::queue<T> empty;
        std::swap(m_queue, empty);
    }

    /// 获取当前队列中元素数量（近似值，仅供监控）
    size_t size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_queue.size();
    }

    /// 队列是否为空
    bool empty() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_queue.empty();
    }

    /// 获取因背压而丢弃的元素总数（用于监控帧丢失率）
    uint64_t getDroppedCount() const {
        return m_droppedCount.load();
    }

    /// 重置丢帧计数
    void resetDroppedCount() {
        m_droppedCount.store(0);
    }

private:
    mutable std::mutex          m_mutex;        ///< 保护队列的互斥锁
    std::condition_variable     m_cond;         ///< 消费者等待条件变量
    std::queue<T>               m_queue;        ///< 底层队列容器
    size_t                      m_maxSize;      ///< 最大容量（0=无限制）
    bool                        m_shutdown;     ///< 关闭标志
    std::atomic<uint64_t>       m_droppedCount{0}; ///< 丢弃元素计数
};
