#include "csv_writer.hpp"

#include "log.hpp"

#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include <boost/interprocess/sync/file_lock.hpp>

// ---------------------------------------------------------------------------
// LockEntry：单个 CSV 文件对应的锁资源（进程内互斥体 + 跨进程文件锁）
// ---------------------------------------------------------------------------

struct CsvWriter::LockEntry
{
    explicit LockEntry(const FilePath& lockPath)
        : fileLock{lockPath.c_str()}
    {
    }

    LockEntry(const LockEntry&) = delete;
    LockEntry& operator=(const LockEntry&) = delete;

    // file_lock 只负责跨进程互斥，同进程内的线程互斥由 processMutex 兜底
    std::mutex processMutex{};
    boost::interprocess::file_lock fileLock;
};

// ---------------------------------------------------------------------------
// ScopedFileLock：RAII 持锁，同时支持 try 语义
// ---------------------------------------------------------------------------

class CsvWriter::ScopedFileLock
{
public:
    ScopedFileLock(const ScopedFileLock&) = delete;
    ScopedFileLock& operator=(const ScopedFileLock&) = delete;
    ScopedFileLock(ScopedFileLock&&) = delete;
    ScopedFileLock& operator=(ScopedFileLock&&) = delete;

    ScopedFileLock(LockEntry& entry, bool tryOnly)
        : m_entry{entry}
    {
        if (tryOnly)
        {
            if (!m_entry.processMutex.try_lock())
            {
                return;
            }
        }
        else
        {
            m_entry.processMutex.lock();
        }
        m_hasProcessLock = true;

        try
        {
            if (tryOnly)
            {
                m_hasFileLock = m_entry.fileLock.try_lock();
            }
            else
            {
                m_entry.fileLock.lock();
                m_hasFileLock = true;
            }
        }
        catch (...)
        {
            releaseProcessLock();
            throw;
        }

        // 跨进程锁没抢到，进程内锁也一并放掉，避免无谓阻塞其它线程
        if (!m_hasFileLock)
        {
            releaseProcessLock();
        }
    }

    ~ScopedFileLock() noexcept
    {
        if (m_hasFileLock)
        {
            try
            {
                m_entry.fileLock.unlock();
            }
            catch (const std::exception& e)
            {
                LOG_ERROR("Failed to unlock csv file lock: {}", e.what());
            }
            catch (...)
            {
                LOG_ERROR("Failed to unlock csv file lock: unknown error");
            }
            m_hasFileLock = false;
        }
        releaseProcessLock();
    }

    bool locked() const noexcept
    {
        return m_hasFileLock;
    }

private:
    void releaseProcessLock() noexcept
    {
        if (m_hasProcessLock)
        {
            m_entry.processMutex.unlock();
            m_hasProcessLock = false;
        }
    }

    LockEntry& m_entry;
    bool m_hasProcessLock{false};
    bool m_hasFileLock{false};
};

namespace
{
    namespace fs = std::filesystem;

    // 用窄字符字面量：path::value_type 在 Windows 是 wchar_t，用 string_view 会多一层转换
    constexpr const char* CSV_LOCK_SUFFIX{".lock"};
    constexpr const char* CSV_TEMP_SUFFIX{".tmp"};
    constexpr const char* CSV_LINE_ENDING{"\r\n"};
    constexpr std::string_view UTF8_BOM{"\xEF\xBB\xBF"};

    // init/shutdown 自身的互斥，与 s_mutex（保护锁表）职责不同，二者不会反向嵌套
    std::mutex& contextMutex()
    {
        static std::mutex mutex{};
        return mutex;
    }

    CsvWriter::FilePath makeKey(const CsvWriter::FilePath& path)
    {
        std::error_code ec{};
        CsvWriter::FilePath canonical{fs::weakly_canonical(path, ec)};
        return ec ? fs::absolute(path) : canonical;
    }

    CsvWriter::FilePath makeLockPath(const CsvWriter::FilePath& dataPath)
    {
        CsvWriter::FilePath lockPath{dataPath};
        lockPath += CSV_LOCK_SUFFIX;
        return lockPath;
    }

    CsvWriter::FilePath makeTempPath(const CsvWriter::FilePath& dataPath)
    {
        CsvWriter::FilePath tempPath{dataPath};
        tempPath += CSV_TEMP_SUFFIX;
        return tempPath;
    }

    // file_lock 底层是 open_existing_file，文件不存在会抛异常，所以必须先确保存在
    void ensureLockFileExists(const CsvWriter::FilePath& lockPath)
    {
        std::error_code ec{};
        if (const CsvWriter::FilePath parent{lockPath.parent_path()}; !parent.empty())
        {
            fs::create_directories(parent, ec);
            if (ec)
            {
                throw std::runtime_error{"Failed to create directory '" + parent.string() + "': " + ec.message()};
            }
        }

        if (fs::exists(lockPath, ec))
        {
            return;
        }

        std::ofstream stream{lockPath, std::ios::binary | std::ios::app};
        if (!stream)
        {
            throw std::runtime_error{"Failed to create lock file '" + lockPath.string() + "'"};
        }
    }

    std::string escapeCsvField(std::string_view field)
    {
        constexpr std::string_view needsQuoting{"\",\r\n"};
        if (field.find_first_of(needsQuoting) == std::string_view::npos)
        {
            return std::string{field};
        }

        std::string out{};
        out.reserve(field.size() + 8);
        out.push_back('"');
        for (const char c : field)
        {
            if (c == '"')
            {
                out.push_back('"'); // RFC4180: 字段内的引号用两个引号转义
            }
            out.push_back(c);
        }
        out.push_back('"');
        return out;
    }

    CsvWriter::CsvData parseCsv(std::string_view text)
    {
        if (text.starts_with(UTF8_BOM))
        {
            text.remove_prefix(UTF8_BOM.size());
        }

        CsvWriter::CsvData rows{};
        std::vector<std::string> row{};
        std::string field{};
        bool inQuotes{false};
        bool quoted{false};

        const auto endField = [&]()
        {
            row.push_back(std::move(field));
            field.clear();
            quoted = false;
        };
        const auto endRecord = [&]()
        {
            endField();
            rows.push_back(std::move(row));
            row.clear();
        };

        for (size_t i{0}; i < text.size(); ++i)
        {
            const char c{text[i]};

            if (inQuotes)
            {
                if (c != '"')
                {
                    field.push_back(c);
                }
                else if (i + 1 < text.size() && text[i + 1] == '"')
                {
                    field.push_back('"');
                    ++i;
                }
                else
                {
                    inQuotes = false;
                }
                continue;
            }

            if (c == '"' && field.empty() && !quoted)
            {
                inQuotes = true;
                quoted = true;
            }
            else if (c == ',')
            {
                endField();
            }
            else if (c == '\r' || c == '\n')
            {
                endRecord();
                if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
                {
                    ++i;
                }
            }
            else
            {
                field.push_back(c);
            }
        }

        // 末尾没有换行符时补收最后一条记录
        if (inQuotes || quoted || !field.empty() || !row.empty())
        {
            endRecord();
        }

        return rows;
    }
} // namespace

// ---------------------------------------------------------------------------
// 静态成员
// ---------------------------------------------------------------------------

std::unique_ptr<std::mutex> CsvWriter::s_mutex{};
std::unique_ptr<CsvWriter::LockMap> CsvWriter::s_locks{};

void CsvWriter::initCsvWriterContext()
{
    const std::lock_guard<std::mutex> guard{contextMutex()};
    if (!s_mutex)
    {
        s_mutex = std::make_unique<std::mutex>();
    }
    if (!s_locks)
    {
        s_locks = std::make_unique<LockMap>();
    }
}

void CsvWriter::shutdownCsvWriterContext()
{
    const std::lock_guard<std::mutex> contextGuard{contextMutex()};
    if (!s_locks && !s_mutex)
    {
        return;
    }

    if (s_mutex)
    {
        const std::lock_guard<std::mutex> mapGuard{*s_mutex};
        if (s_locks)
        {
            s_locks->clear();
        }
    }

    s_locks.reset();
    s_mutex.reset();
}

// ---------------------------------------------------------------------------
// 构造 / 析构
// ---------------------------------------------------------------------------

CsvWriter::CsvWriter(const FilePath& path)
    : m_filePath{makeKey(path)}
{
    const FilePath lockPath{makeLockPath(m_filePath)};
    ensureLockFileExists(lockPath);

    initCsvWriterContext();

    const std::lock_guard<std::mutex> mapGuard{*s_mutex};
    if (const auto it{s_locks->find(m_filePath)}; it != s_locks->end())
    {
        if (auto entry{it->second.lock()}; entry)
        {
            m_lock = std::move(entry);
            return;
        }
        s_locks->erase(it);
    }

    // 顺带清理已失效条目，避免长时间运行累积
    for (auto it{s_locks->begin()}; it != s_locks->end();)
    {
        it = it->second.expired() ? s_locks->erase(it) : std::next(it);
    }

    auto entry{std::make_shared<LockEntry>(lockPath)};
    s_locks->emplace(m_filePath, entry);
    m_lock = std::move(entry);
}

CsvWriter::~CsvWriter() noexcept
{
    if (!m_lock)
    {
        return;
    }

    m_lock.reset();

    const std::lock_guard<std::mutex> contextGuard{contextMutex()};
    if (!s_locks || !s_mutex)
    {
        return;
    }

    const std::lock_guard<std::mutex> mapGuard{*s_mutex};
    if (const auto it{s_locks->find(m_filePath)}; it != s_locks->end() && it->second.expired())
    {
        s_locks->erase(it);
    }
}

// ---------------------------------------------------------------------------
// 异步接口
// ---------------------------------------------------------------------------

std::future<std::pair<bool, CsvWriter::CsvData>> CsvWriter::tryAsyncRead()
{
    // 捕获锁条目与路径的拷贝，不捕获 this，避免 CsvWriter 先于任务析构
    return std::async(
        std::launch::async,
        [entry{m_lock}, path{m_filePath}]() -> std::pair<bool, CsvData>
        {
            ScopedFileLock guard{*entry, true};
            if (!guard.locked())
            {
                return {false, {}};
            }

            try
            {
                return {true, readCsv(path)};
            }
            catch (const std::exception& e)
            {
                LOG_ERROR("Failed to read csv '{}': {}", path.string(), e.what());
                return {false, {}};
            }
        });
}

std::future<CsvWriter::CsvData> CsvWriter::asyncRead()
{
    return std::async(
        std::launch::async,
        [entry{m_lock}, path{m_filePath}]() -> CsvData
        {
            const ScopedFileLock guard{*entry, false};
            return readCsv(path);
        });
}

std::future<bool> CsvWriter::tryWrite(CsvData data)
{
    return std::async(
        std::launch::async,
        [entry{m_lock}, path{m_filePath}, data{std::move(data)}]() mutable -> bool
        {
            ScopedFileLock guard{*entry, true};
            if (!guard.locked())
            {
                return false;
            }

            try
            {
                writeCsv(path, data);
                return true;
            }
            catch (const std::exception& e)
            {
                LOG_ERROR("Failed to write csv '{}': {}", path.string(), e.what());
                return false;
            }
        });
}

std::future<void> CsvWriter::write(CsvData data)
{
    return std::async(
        std::launch::async,
        [entry{m_lock}, path{m_filePath}, data{std::move(data)}]() mutable
        {
            const ScopedFileLock guard{*entry, false};
            writeCsv(path, data);
        });
}

// ---------------------------------------------------------------------------
// 同步读写（调用方需已持锁）
// ---------------------------------------------------------------------------

void CsvWriter::writeCsv(const FilePath& path, const CsvData& data)
{
    std::error_code ec{};
    if (const FilePath parent{path.parent_path()}; !parent.empty())
    {
        fs::create_directories(parent, ec);
        if (ec)
        {
            throw std::runtime_error{"Failed to create directory '" + parent.string() + "': " + ec.message()};
        }
    }

    const FilePath tempPath{makeTempPath(path)};

    {
        std::ofstream stream{tempPath, std::ios::binary | std::ios::trunc};
        if (!stream)
        {
            throw std::runtime_error{"Failed to open temp csv '" + tempPath.string() + "' for writing"};
        }

        for (const auto& row : data)
        {
            for (size_t i{0}; i < row.size(); ++i)
            {
                if (i != 0)
                {
                    stream << ',';
                }
                stream << escapeCsvField(row[i]);
            }
            stream << CSV_LINE_ENDING;
        }

        stream.flush();
        if (!stream)
        {
            throw std::runtime_error{"Failed to write temp csv '" + tempPath.string() + "'"};
        }
    } // 必须先关闭流，再 rename

    // 原子替换：锁挂在独立的 .lock 文件上，数据文件被替换不会让其它进程的锁失效
    fs::rename(tempPath, path, ec);
    if (ec)
    {
        std::error_code removeEc{};
        fs::remove(tempPath, removeEc);
        throw std::runtime_error{"Failed to rename '" + tempPath.string() + "' to '" + path.string() + "': " + ec.message()};
    }
}

CsvWriter::CsvData CsvWriter::readCsv(const FilePath& path)
{
    std::error_code ec{};
    if (!fs::exists(path, ec))
    {
        return {}; // 文件不存在视为空表，而不是错误
    }

    std::ifstream stream{path, std::ios::binary};
    if (!stream)
    {
        throw std::runtime_error{"Failed to open csv '" + path.string() + "' for reading"};
    }

    std::ostringstream buffer{};
    buffer << stream.rdbuf();
    if (stream.bad())
    {
        throw std::runtime_error{"Failed to read csv '" + path.string() + "'"};
    }

    return parseCsv(buffer.str());
}
