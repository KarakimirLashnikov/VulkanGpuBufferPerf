#pragma once

#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <vector>
#include <future>
#include <utility>
#include <filesystem>

/**
 * @brief 线程安全（同进程多线程）+ 进程安全（多进程）的 CSV 读写器。
 *
 * 同步策略
 * --------
 * - 每个 CSV 在全局锁表中对应一个 LockEntry = { 进程内 std::mutex, 跨进程 boost::interprocess::file_lock }。
 *   boost 文档明确说明 file_lock "can't guarantee synchronization between threads of the same process"
 *   （POSIX 下走 fcntl，锁是进程级的），因此进程内互斥体与跨进程文件锁缺一不可。
 * - 文件锁作用在独立的 "<csv>.lock" 文件上，数据文件通过 "写 .tmp + rename" 原子替换。
 *   这样替换数据文件不会让其它进程已持有的锁句柄失效（rename 换 inode 是经典坑）。
 * - 同路径的多个 CsvWriter 共享同一个 LockEntry，通过 weak_ptr 表复用，最后一个使用者析构时回收。
 *
 * 生命周期
 * --------
 * - initCsvWriterContext() / shutdownCsvWriterContext() 显式控制全局锁表，避免静态对象析构顺序问题。
 *   所有接口在未显式初始化时会惰性初始化，不会因忘记调用 init 而空指针崩溃。
 * - shutdown 之后不应再使用本类；若确实需要，再次调用 initCsvWriterContext() 重建即可。
 *
 * 使用注意
 * --------
 * - std::async 返回的 future 析构时会阻塞等待任务结束（标准行为）。若想"发射后不管"，
 *   请把 future 转成 std::shared_future 或自行保存。
 * - write()/asyncRead() 通过 future 传播异常；tryWrite()/tryAsyncRead() 失败时返回 false 并记录日志。
 * - 异步接口按值接收 CsvData 并移动进任务，避免调用方传入临时对象导致的悬垂引用。
 */
class CsvWriter
{
public:
    using CsvData = std::vector<std::vector<std::string>>;
    using FilePath = std::filesystem::path;

    explicit CsvWriter(const FilePath& path);
    ~CsvWriter() noexcept;

    CsvWriter(const CsvWriter&) = default;
    CsvWriter& operator=(const CsvWriter&) = default;
    CsvWriter(CsvWriter&&) noexcept = default;
    CsvWriter& operator=(CsvWriter&&) noexcept = default;

    /** @brief 显式创建全局锁表，幂等。 */
    static void initCsvWriterContext();
    /** @brief 销毁全局锁表，幂等。应在所有 CsvWriter 析构之前调用。 */
    static void shutdownCsvWriterContext();

    /** @brief 尝试读取；拿不到锁返回 {false, {}}，不会阻塞。 */
    std::future<std::pair<bool, CsvData>> tryAsyncRead();
    /** @brief 阻塞等待锁后读取。 */
    std::future<CsvData> asyncRead();

    /** @brief 尝试写入；拿不到锁返回 false，不会阻塞。 */
    std::future<bool> tryWrite(CsvData data);
    /** @brief 阻塞等待锁后写入。 */
    std::future<void> write(CsvData data);

private:
    struct LockEntry;
    class ScopedFileLock;

    using LockMap = std::map<FilePath, std::weak_ptr<LockEntry>>;

    // 静态成员用 unique_ptr 而非值类型，由 init/shutdown 显式管理生命周期，规避静态析构顺序问题
    static std::unique_ptr<std::mutex> s_mutex; // 保护 s_locks
    static std::unique_ptr<LockMap> s_locks;

    static void writeCsv(const FilePath& path, const CsvData& data);
    static CsvData readCsv(const FilePath& path);

    FilePath m_filePath{};               // 规范化后的绝对路径，兼作锁表 key
    std::shared_ptr<LockEntry> m_lock{}; // 保证异步任务存续期间锁条目存活
};
