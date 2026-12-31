#include "Downloader/DownloaderImpl.h"
#include "uri.h"
#include "HTTP/HttpManager.h"
#include "Downloader/download-file.capnp.h"
#include <delegate_macros.h>
#include <simple_error.h>
#include <dir_util.h>
#include <FunctionExitHelper.h>
#include <simple_math.h>
#include <simple_uuid.h>
#include <hex.h>
#include <singleton.h>
#include <capnp/message.h>
#include <capnp/serialize-packed.h>
#include <CharBuffer.h>
#include <string_convert.h>
#include <simple_os_defs.h>
#include <chrono>
#include <LoggerHelper.h>
#include <thread>
#include <regex>
constexpr char DownloadTempExtensionStr[] = "tmp";
constexpr char DownloadDiskDataExtensionStr[] = "downloaddata";

// max size of a file chunk
static constexpr uint32_t DOWNLOAD_FILE_CHUNK_SIZE = 4 * 1024 * 1024;



class FDownloadFile;
class FDownloadBuf;
/**
* A struct present a chunk in file to download
*/
typedef struct file_chunk_t {
    uint32_t ChunkIndex{ 0 };
    uint32_t DownloadSize{ 0 };
    std::shared_ptr<FDownloadFile> File;
    std::shared_ptr<FDownloadBuf> Buf;
    char* BufCursor{ nullptr };
    std::pair<uint64_t, uint64_t> GetRange();
    uint64_t GetChunkSize() {
        return GetRange().second - GetRange().first;
    }
}file_chunk_t;

/**
* A class present a buf that many file chunk write to.
* Send to IO thread when all file chunk download complete.
*/
class  FDownloadBuf : public std::enable_shared_from_this<FDownloadBuf> {
public:

    FDownloadBuf(uint32_t length) {
        Len = length;
        Buf = (char*)malloc(Len);
    }
    ~FDownloadBuf() {
        if (Buf) {
            free(Buf);
        }
    }
    bool InsertInBuf(std::shared_ptr < file_chunk_t> pchunk);
    bool RemoveChunk(std::shared_ptr < file_chunk_t> pchunk);

    char* Buf{ nullptr };
    uint32_t Len;
    std::list<std::shared_ptr<file_chunk_t>> ChunkList;
};

/**
* A class present a file to be downloaded
*/
template<class T>
concept StringLike = std::is_convertible_v<T, std::string_view>;
class FDownloadFile : public std::enable_shared_from_this<FDownloadFile> {
public:

    FDownloadFile(std::string url, std::string folder);
    FDownloadFile(std::string url, FCharBuffer& content);
    FDownloadFile(std::string url, std::u8string_view path);

    ~FDownloadFile();
    void SetStatus(EFileTaskStatus status) {
        Status = status;
        auto DataBuilder = MessageBuilder.getRoot<DownloadFileDiskData>();
        DataBuilder.setStatus(std::to_underlying(Status));
    }
    bool Init();
    bool UpdateOnlineFilename(std::string_view filename);
    void SetFileSize(int64_t size);
    std::shared_ptr<file_chunk_t> GetNotDownloadFilechunk();
    void RevertDownloadFilechunk(uint32_t ChunkIndex);
    bool IsAllChunkInDownload();
    uint64_t GetDownloadSize();
    bool IsIntact();
    void SaveRecoveryInfo();
    size_t SaveDate(void* ptr, int64_t len);
    size_t SaveDate(std::shared_ptr<file_chunk_t> file_chunk);
    bool CompleteChunk(std::shared_ptr<file_chunk_t> file_chunk);
    uint64_t GetChunkSize(uint32_t index);
    void CloseFileStream();

    template<StringLike T>
    void Finish(EDownloadCode err, T&& msg) {
        Status = EFileTaskStatus::Finished;
        Code = err;
        ErrorMsg = msg;
        CloseFileStream();
    }
    void Finish(EDownloadCode err) {
        Finish(err, "");
    }

    EFileTaskStatus Status{ EFileTaskStatus::Idle };
    EDownloadCode Code{ EDownloadCode::OK };
    std::string ID;
    std::string ErrorMsg;
    std::string URL;
    std::atomic_int64_t Size{ 0 };
    std::atomic_uint64_t DownloadSize{ 0 };
    std::atomic_uint64_t PreDownloadSize{ 0 };
    std::atomic_uint64_t LastTime;
    std::atomic_uint64_t PreTime;
    std::atomic_bool bTriggerProgressCB{ false };
    // Cancellation quiescence (see FDownloader::CancelTask + Tick/TickIO/TransferBuf):
    // CancelTask flips Status to EFileTaskStatus::Cancelling and cancels every tracked HTTP
    // request; Tick stops issuing new requests for it. InBufChunks = chunks currently sitting in
    // some FDownloadBuf::ChunkList (BufPool, BufInIO, or in flight over HTTP); TickIO only erases
    // a chunk after SaveDate wrote it. Requests = in-flight HTTP requests (chunk GETs, the HEAD
    // probe, the no-content-length GET). A Cancelling file completes (delegate CANCELLED + remove)
    // only once InBufChunks is 0 and Requests is empty.
    std::atomic_int  InBufChunks{ 0 };
    std::string Path;
    std::string WorkPath;
    std::string FileName;

    FCharBuffer* Content{ nullptr };
    kj::Array<uint8_t> ChunksCompleteFlag;
    kj::Array<uint8_t> ChunksDownloadFlag;

    uint32_t ChunkNum{ 0 };
    capnp::MallocMessageBuilder MessageBuilder;
    std::unordered_map<HttpRequestPtr, std::shared_ptr<file_chunk_t>> Requests;
    bool bPause{ false };
    bool bRecoveryInfo{ true };
    FDownloadProgressDelegate DownloadProgressDelegate;
    FDownloadFinishedDelegate DownloadFinishedDelegate;
    FGetFileInfoDelegate GetFileInfoDelegate;
    FRawFile FileStream;
    FRawFile RecoveryInfoFile;
private:
    void GenProgressData(std::shared_ptr<file_chunk_t> file_chunk);

    FDownloadFile() = delete;
};

FDownloadFile::FDownloadFile(std::string url, std::u8string_view path):Path(ConvertU8ViewToView(path)), URL(url) {}

FDownloadFile::FDownloadFile(std::string url, std::string path) : FDownloadFile(url, ConvertViewToU8View(path)) {}
FDownloadFile::FDownloadFile(std::string url, FCharBuffer& content) : Content(&content), URL(url), bRecoveryInfo(false) {

}

FDownloadFile::~FDownloadFile()
{
    if (FileStream.IsOpen()) {
        FileStream.Close();
    }
}

bool FDownloadFile::Init()
{
    if (Content) {
        return true;
    }
    auto DataBuilder = MessageBuilder.initRoot<DownloadFileDiskData>();
    DataBuilder.setUrl(URL);


    std::filesystem::path path = ConvertViewToU8View(Path);
    if (!path.is_absolute()) {
        path = std::filesystem::current_path() / path;
        path = path.lexically_normal();
        Path = ConvertU8ViewToView(path.u8string());
    }

    if (DirUtil::IsDirectory(path.u8string())) {
        WorkPath = ConvertU8ViewToView(path.u8string());
        Path.clear();
    }
    else if (*Path.rbegin() == std::filesystem::path::preferred_separator) {
        WorkPath = ConvertU8ViewToView(path.u8string());
        Path.clear();
    }
    else {
        WorkPath = ConvertU8ViewToView(path.parent_path().u8string());
        DataBuilder.setPath(Path);
    }

    auto& pathBuf = *FPathBuf::GetThreadSingleton();
    pathBuf.SetPath(ConvertViewToU8View( WorkPath));
    if (!DirUtil::CreateDir(pathBuf)) {
        return false;
    }

    if (ID.empty()) {
        char hexUUIDBuf[bin_to_hex_length(UUID_128_BYTES) + 1];
        uint8_t uuidBuf[UUID_128_BYTES];
        generate_uuid_128(uuidBuf);
        to_lower_hex(hexUUIDBuf, uuidBuf, UUID_128_BYTES);
        ID.assign(hexUUIDBuf, hexUUIDBuf + bin_to_hex_length(UUID_128_BYTES));
    }

    std::filesystem::path TempPath = WorkPath;
    TempPath.append(ID + "." + DownloadTempExtensionStr);
    pathBuf.SetPathW(TempPath.u16string());
    if (FileStream.Open(pathBuf, UTIL_OPEN_ALWAYS, Size) != ERR_SUCCESS) {
        SIMPLELOG_LOGGER_ERROR(nullptr, "open file failed path:{}", TempPath.string());
        return false;
    };

    std::filesystem::path RecoveryInfoPath = WorkPath;
    RecoveryInfoPath.append(ID + "." + DownloadDiskDataExtensionStr);
    pathBuf.SetPathW(RecoveryInfoPath.u16string());
    if (RecoveryInfoFile.Open(pathBuf, UTIL_OPEN_ALWAYS) != ERR_SUCCESS) {
        SIMPLELOG_LOGGER_ERROR(nullptr, "open file failed path:{}", RecoveryInfoPath.string());
        return false;
    };

    return true;
}

bool FDownloadFile::UpdateOnlineFilename(std::string_view filename)
{
    FileName = filename;
    if (Content) {
        return false;
    }

    if (!Path.empty()) {
        return false;
    }
    std::filesystem::path path(ConvertViewToU8View(WorkPath));
    path /= filename;
    Path = ConvertU8ViewToView(path.u8string());
    auto DataBuilder = MessageBuilder.getRoot<DownloadFileDiskData>();
    DataBuilder.setPath(Path);
    return true;

}

void FDownloadFile::SetFileSize(int64_t size)
{
    Size.store(size);
    if (size > 0) {
        ChunkNum = CEIL_INTEGER(Size, DOWNLOAD_FILE_CHUNK_SIZE);
        auto byteNum = CEIL_INTEGER(ChunkNum, CHAR_BIT);
        ChunksCompleteFlag = kj::heapArray<uint8_t>(byteNum);
        ChunksDownloadFlag = kj::heapArray<uint8_t>(byteNum);
        for (int i = 0; i < byteNum; i++) {
            ChunksCompleteFlag[i] = 0;
            ChunksDownloadFlag[i] = 0;
        }
        if (Content) {
            Content->Reserve(size + 1);
            Content->SetLength(size);
        }
        else {
            auto DataBuilder = MessageBuilder.getRoot<DownloadFileDiskData>();
            DataBuilder.setSize(size);
            DataBuilder.setChunkNum(ChunkNum);
            DataBuilder.setChunksCompleteFlag(ChunksCompleteFlag);
        }
    }
}

std::shared_ptr<file_chunk_t> FDownloadFile::GetNotDownloadFilechunk()
{
    std::shared_ptr<FDownloadFile> my;
    try {
        my = shared_from_this();
    }
    catch (std::bad_weak_ptr& e) {
        SIMPLELOG_LOGGER_ERROR(nullptr, "GetNotDownloadFilechunk without shared_ptr");
        return nullptr;
    }
    auto pchunk = std::make_shared<file_chunk_t>();
    pchunk->File = my;
    for (int i = 0; i < ChunksDownloadFlag.size() - 1; i++) {
        if (ChunksDownloadFlag[i] == UCHAR_MAX) {
            continue;
        }
        for (uint32_t j = 0; j < CHAR_BIT; j++) {
            auto mask = uint8_t(1) << j;
            if ((ChunksDownloadFlag[i] & mask) == 0) {
                ChunksDownloadFlag[i] |= mask;
                pchunk->ChunkIndex = i * CHAR_BIT + j;
                return pchunk;
            }
        }
    }
    auto lastnum = ChunkNum % CHAR_BIT;
    lastnum = lastnum == 0 ? CHAR_BIT : lastnum;
    auto& lastbyte = ChunksDownloadFlag.back();
    for (uint32_t j = 0; j < lastnum; j++) {
        auto mask = uint8_t(1) << j;
        if ((lastbyte & mask) == 0) {
            lastbyte |= mask;
            pchunk->ChunkIndex = ChunkNum - lastnum + j;
            return pchunk;
        }
    }
    return nullptr;
}

void FDownloadFile::RevertDownloadFilechunk(uint32_t ChunkIndex)
{
    auto j = ChunkIndex % CHAR_BIT;
    auto i = ChunkIndex / CHAR_BIT;
    auto mask = ~(uint8_t(1) << j);
    ChunksDownloadFlag[i] &= mask;
}

bool FDownloadFile::IsAllChunkInDownload()
{
    auto lastnum = ChunkNum % CHAR_BIT;
    lastnum = lastnum == 0 ? CHAR_BIT : lastnum;
    auto lastbyte = ChunksDownloadFlag.back();
    if (lastbyte == UCHAR_MAX >> (CHAR_BIT - lastnum)) {
        return true;
    }
    return false;
}

uint64_t FDownloadFile::GetDownloadSize() {
    uint64_t DownloadSize;
    for (uint32_t i = 0; i < ChunksCompleteFlag.size() - 1; i++) {
        auto s = ChunksCompleteFlag[i];
        if (ChunksCompleteFlag[i] == UCHAR_MAX) {
            DownloadSize += DOWNLOAD_FILE_CHUNK_SIZE * 8;
        }
        for (uint32_t j = 0; j < CHAR_BIT; j++) {
            auto mask = uint8_t(1) << j;
            if ((ChunksCompleteFlag[i] & mask) != 0) {
                DownloadSize += DOWNLOAD_FILE_CHUNK_SIZE;
            }
        }
    }
    auto lastnum = ChunkNum % CHAR_BIT;
    lastnum = lastnum == 0 ? CHAR_BIT : lastnum;
    auto& lastbyte = ChunksCompleteFlag.back();
    for (uint32_t j = 0; j < lastnum; j++) {
        auto mask = uint8_t(1) << j;

        if ((lastbyte & mask) != 0) {
            DownloadSize += DOWNLOAD_FILE_CHUNK_SIZE;
        }
    }
    return DownloadSize;
}
bool FDownloadFile::IsIntact()
{
    return Size == GetDownloadSize();
}


size_t FDownloadFile::SaveDate(void* ptr, int64_t len)
{
    if (Content) {
        Content->Append((char*)ptr, len);
    }
    else {
        int32_t res;
        res = FileStream.Write(ptr, len);
        if (res != ERR_SUCCESS) {
            return 0;
        }
    }
    return len;
}

size_t FDownloadFile::SaveDate(std::shared_ptr<file_chunk_t>  file_chunk)
{
    auto range = file_chunk->GetRange();
    auto& [beginIdx, endIdx] = range;
    if (Content) {
        memcpy(Content->Data() + beginIdx, file_chunk->BufCursor, file_chunk->GetChunkSize());
    }
    else {
        int32_t res;
        res = FileStream.Seek(beginIdx);
        if (res != ERR_SUCCESS) {
            return 0;
        }
        res = FileStream.Write(file_chunk->BufCursor, file_chunk->GetChunkSize());
        if (res != ERR_SUCCESS) {
            return 0;
        }
        FileStream.Flush();
    }
    return  file_chunk->GetChunkSize();
}



bool FDownloadFile::CompleteChunk(std::shared_ptr<file_chunk_t> file_chunk)
{
    assert(file_chunk->File.get() == this);
    ChunksCompleteFlag[file_chunk->ChunkIndex / 8] |= (uint8_t(1) << file_chunk->ChunkIndex % 8);
    GenProgressData(file_chunk);
    auto DataBuilder = MessageBuilder.getRoot<DownloadFileDiskData>();
    DataBuilder.setChunksCompleteFlag(ChunksCompleteFlag);
    DataBuilder.setDownloadSize(DownloadSize);
    return true;
}

uint64_t FDownloadFile::GetChunkSize(uint32_t index)
{
    if (Size / DOWNLOAD_FILE_CHUNK_SIZE > index) {
        return DOWNLOAD_FILE_CHUNK_SIZE;
    }
    return Size % DOWNLOAD_FILE_CHUNK_SIZE;
}

void FDownloadFile::CloseFileStream()
{
    std::string FilePath = FileStream.GetFilePath();
    std::string RecoveryFilePath = RecoveryInfoFile.GetFilePath();

    if (FileStream.IsOpen()) {
        FileStream.Close();
    }
    if (RecoveryInfoFile.IsOpen()) {
        RecoveryInfoFile.Close();
    }
    if (Code == EDownloadCode::OK) {
        if (DownloadSize == Size) {
            if (!Content) {
                DirUtil::Rename(ConvertViewToU8View(FilePath), ConvertStringToU8View(Path));
            }
        }
        if (bRecoveryInfo) {
            DirUtil::Delete(ConvertViewToU8View(RecoveryFilePath));
        }
    }
    else {
        DirUtil::Delete(ConvertViewToU8View(FilePath));
        if (bRecoveryInfo) {
            DirUtil::Delete(ConvertViewToU8View(RecoveryFilePath));
        }
    }


}

void FDownloadFile::GenProgressData(std::shared_ptr<file_chunk_t> chunk)
{
    auto presize = DownloadSize.fetch_add(chunk->GetChunkSize());
    PreDownloadSize.store(presize);
    auto now = std::chrono::steady_clock::now();
    auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    auto prestamp = LastTime.exchange(stamp);
    PreTime.store(prestamp);
    bTriggerProgressCB = true;
}

void FDownloadFile::SaveRecoveryInfo()
{
    if (!bRecoveryInfo) {
        return;
    }
    auto DataBuilder = MessageBuilder.getRoot<DownloadFileDiskData>();
    capnp::writePackedMessageToFd((int)RecoveryInfoFile.GetFD(), MessageBuilder);
}

bool FDownloadBuf::InsertInBuf(std::shared_ptr < file_chunk_t> pchunk) {
    std::shared_ptr<FDownloadBuf> my;
    try {
        my = shared_from_this();
    }
    catch (std::bad_weak_ptr& e) {
        SIMPLELOG_LOGGER_ERROR(nullptr, "InsertInBuf without shared_ptr");
        return false;
    }
    auto range = pchunk->GetRange();
    auto len = range.second - range.first;
    pchunk->Buf = my;
    auto cursor = Buf;
    for (auto itr = ChunkList.begin(); itr != ChunkList.end(); std::advance(itr, 1)) {
        auto& pold_chunk = *itr;
        auto old_range = pold_chunk->GetRange();
        if (pold_chunk->BufCursor - cursor >= len) {
            ChunkList.insert(itr, pchunk);
            pchunk->BufCursor = cursor;
            pchunk->File->InBufChunks.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        cursor = pold_chunk->BufCursor + old_range.second - old_range.first;
    }
    if (Buf + Len - cursor >= len) {
        ChunkList.push_back(pchunk);
        pchunk->BufCursor = cursor;
        pchunk->File->InBufChunks.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool FDownloadBuf::RemoveChunk(std::shared_ptr<file_chunk_t> pchunk)
{
    auto itr = std::find(ChunkList.cbegin(), ChunkList.cend(), pchunk);
    if (itr == ChunkList.cend()) {
        return false;
    }
    ChunkList.erase(itr);
    pchunk->File->InBufChunks.fetch_sub(1, std::memory_order_relaxed);
    pchunk->Buf.reset();
    pchunk->BufCursor = nullptr;
    return true;
}

IDownloader* IDownloader::Instance()
{
    return FDownloader::Instance();
}

DownloadTaskHandle_t FDownloader::LoadDiskDataFile(FPathBuf& path, std::error_code& ec)
{
    std::filesystem::path filePath = path.GetBufW();
    if (!filePath.extension().string().contains(DownloadDiskDataExtensionStr)) {
        ec = std::make_error_code(std::errc::invalid_argument);
        return NullHandle;
    }
    FRawFile file;
    if (file.Open(path, UTIL_OPEN_EXISTING) != ERR_SUCCESS) {
        ec = std::make_error_code(std::errc::io_error);
        return NullHandle;
    }
    auto diskDataPath = filePath.replace_extension(DownloadTempExtensionStr);
    if (file.GetSize() == 0 || !DirUtil::IsExist(diskDataPath.u8string())) {
        file.Close();
        DirUtil::Delete(filePath.u8string());
        DirUtil::Delete(diskDataPath.u8string());
        ec = std::make_error_code(std::errc::invalid_argument);
        return NullHandle;
    }
    ::capnp::PackedFdMessageReader message((int)file.GetFD());
    DownloadFileDiskData::Reader downloadFileDiskData = message.getRoot<DownloadFileDiskData>();
    FDownloadFile* df = new FDownloadFile(downloadFileDiskData.getUrl(), downloadFileDiskData.getPath());
    df->Status = EFileTaskStatus(downloadFileDiskData.getStatus());
    df->ChunkNum = downloadFileDiskData.getChunkNum();
    df->DownloadSize = downloadFileDiskData.getDownloadSize();
    df->ChunksCompleteFlag = kj::heapArray<uint8_t>(downloadFileDiskData.getChunksCompleteFlag().size());
    df->ChunksDownloadFlag = kj::heapArray<uint8_t>(downloadFileDiskData.getChunksCompleteFlag().size());

    df->Size = downloadFileDiskData.getSize();
    df->Path = downloadFileDiskData.getPath().cStr();
    df->URL = downloadFileDiskData.getUrl().cStr();
    for (int i = 0; i < downloadFileDiskData.getChunksCompleteFlag().size(); i++) {
        df->ChunksCompleteFlag[i] = downloadFileDiskData.getChunksCompleteFlag()[i];
        df->ChunksDownloadFlag[i] = downloadFileDiskData.getChunksCompleteFlag()[i];
    }
    file.Close();
    df->WorkPath = ConvertU8ViewToView( filePath.parent_path().u8string());
    df->ID = filePath.stem().string();

    return AddTask(df,ec);
}

FDownloader::FDownloader() {
    pHttpManager = IHttpManager::GetNamedClassSingleton(CURL_HTTP_MANAGER_NAME);
}

DownloadTaskHandle_t FDownloader::InsertFilePath(std::u8string_view path,DownloadTaskHandle_t handle)
{
    auto viewItr = FilePathView.find(path);
    if (viewItr != FilePathView.end()) {
        return viewItr->second;
    }
    auto eViewRes = FilePathView.try_emplace(path, handle);
    return handle;
}

std::shared_ptr<TaskStatus_t> FDownloader::GetTaskStatus(std::shared_ptr<FDownloadFile> pfile)
{
    auto& status = *OutStatus;

    status.DownloadSize = pfile->DownloadSize.load();
    status.PreDownloadSize = pfile->PreDownloadSize.load();
    status.LastTime = pfile->LastTime.load();
    status.PreTime = pfile->PreTime.load();
    status.IsComplete = pfile->Status == EFileTaskStatus::Finished;

    status.ChunksCompleteFlag.resize(pfile->ChunksCompleteFlag.size());
    for (int i = 0; i < pfile->ChunksCompleteFlag.size(); i++) {
        status.ChunksCompleteFlag[i] = pfile->ChunksCompleteFlag[i];
    }
    return OutStatus;
}

std::shared_ptr<DownloadFileInfo> FDownloader::GetTaskInfo(std::shared_ptr<FDownloadFile> pfile) {
    auto& info = *OutFileInfo;
    info.FilePath = ConvertViewToU8View(pfile->Path);
    info.FileName = ConvertViewToU8View(pfile->FileName);
    info.URL = ConvertViewToU8View(pfile->URL);
    info.ChunkNum = pfile->ChunkNum;
    return OutFileInfo;
}
DownloadTaskHandle_t FDownloader::AddTask(FDownloadFile* file, std::error_code& ec)
{
    if (!file->Path.empty()) {
        auto itr = FilePathView.find(ConvertViewToU8View(file->Path));
        if (itr != FilePathView.end()) {
            ec = utilpp::make_common_used_error(utilpp::ECommonUsedError::CUE_DUPLICATE_CALL);
            return itr->second;
        }
    }
    auto respair = Files.try_emplace(DownloadTaskHandle(DownloadTaskHandle_t::task_count), file);
    file->Init();
    if (!file->Path.empty()) {
        InsertFilePath(ConvertViewToU8View(file->Path), respair.first->first);
    }
    file->SaveRecoveryInfo();
    return respair.first->first;
}

void FDownloader::TransferBuf()
{

    for (auto pool_itr = BufPool.begin(); pool_itr != BufPool.end();) {
        auto& pbuf = *pool_itr;
        auto itr = pbuf->ChunkList.begin();
        for (; itr != pbuf->ChunkList.end(); std::advance(itr, 1)) {
            auto& pchunk = *itr;
            auto range = pchunk->GetRange();
            if (pchunk->DownloadSize != range.second - range.first) {
                break;
            }
        }
        if (itr == pbuf->ChunkList.end() && pbuf->ChunkList.size() > 0) {
            BufInIO.enqueue(pbuf);
            pool_itr = BufPool.erase(pool_itr);
        }
        else {
            std::advance(pool_itr, 1);
        }
    }

    do {
        auto count = BufIOComplete.try_dequeue_bulk(BufIOCompleteBuf, BUF_NUM);
        if (count == 0) {
            break;
        }
        for (int i = 0; i < count; i++) {
            auto& buf = BufIOCompleteBuf[i];
            // Chunks TickIO failed to save are still in the list; they never leave through
            // TickIO's erase. Account for them and fail the file here (Tick/TransferBuf is main).
            for (auto& pchunk : buf->ChunkList) {
                auto& pFile = pchunk->File;
                pFile->InBufChunks.fetch_sub(1, std::memory_order_relaxed);
                if (pFile->Status != EFileTaskStatus::Finished) {
                    pFile->Finish(EDownloadCode::INTERNAL_ERROR, "SaveDate error");
                }
            }
            buf->ChunkList.clear();
            BufPool.push_back(buf);
        }
    } while (true);
}

std::shared_ptr<FDownloadBuf> FDownloader::InsertInBuf(std::shared_ptr < file_chunk_t> chunk)
{
    for (auto& pbuf : BufPool) {
        auto res = pbuf->InsertInBuf(chunk);
        if (res) {
            return pbuf;
        }
    }
    return nullptr;
}

void FDownloader::StartDownloadWithoutContentLength(std::shared_ptr<FDownloadFile> pfile)
{
    auto& HttpManager = *pHttpManager;
    auto req = HttpManager.NewRequest();
    req->SetURL(pfile->URL);
    req->SetVerb(VERB_GET);
    req->SetHeader("user-agent", "Downloader");
    req->EnableRespContent(false);
    req->OnHttpThreadRespContentReceive() = [pfile](HttpRequestPtr, int64_t oldSize, int64_t newSize, void* ptr, int64_t len) {
        pfile->DownloadSize = newSize;
        pfile->PreDownloadSize = oldSize;
        auto now = std::chrono::steady_clock::now();
        auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        auto prestamp = pfile->LastTime.exchange(stamp);
        pfile->PreTime.store(prestamp);
        pfile->SaveDate(ptr, len);
        pfile->bTriggerProgressCB = true;
        };
    req->OnProcessRequestComplete() = [pfile](HttpRequestPtr req, HttpResponsePtr resp, bool res) {
        // Drains the gate in Tick (Requests.empty()) before doing anything else.
        pfile->Requests.erase(req);
        if (!res) {
            if (req->GetStatus() == EHttpRequestStatus::Cancelled) {
                // User cancellation: this path writes Content from the Io thread inside the
                // receive callback, so the file must not complete until the request actually
                // stopped. Tick reports CANCELLED once the gate is quiet.
                return;
            }
            pfile->Finish(EDownloadCode::SERVER_ERROR, "net failed");
            return;
        }
        pfile->Finish(EDownloadCode::OK);
        };
    HttpManager.ProcessRequest(req);
    pfile->Requests.try_emplace(req, nullptr);
}

FDownloader* FDownloader::Instance() {
    static std::atomic<FDownloader*> atomic_downloader;
    FDownloader* downloader = atomic_downloader.load();
    if (!downloader) {
        FDownloader* expect{ nullptr };
        if (atomic_downloader.compare_exchange_strong(expect, new FDownloader())) {
            downloader = atomic_downloader.load();
            for (int i = 0; i < BUF_NUM; i++) {
                auto ptr = std::make_shared<FDownloadBuf>(BUF_CHUNK_NUM * DOWNLOAD_FILE_CHUNK_SIZE);
                downloader->BufPool.push_back(ptr);
                if (downloader->BufPool.size() <= i) {
                    delete downloader;
                    break;
                }
                if (!downloader->BufPool.back()->Buf) {
                    delete downloader;
                    break;
                }
            }
            downloader->OutStatus = std::make_shared<TaskStatus_t>();
            downloader->OutFileInfo = std::make_shared<DownloadFileInfo_t>();
        }
    }

    return atomic_downloader.load();
}
FDownloader::~FDownloader()
{}
FDownloadTaskIterator FDownloader::Begin() {
    FDownloadTaskIterator outitr;
    auto internalItr = std::make_unique<FIterator>(this);
    internalItr->Itr = Files.begin();
    outitr.itr = std::move(internalItr);
    return outitr;
}
FDownloadTaskIterator FDownloader::End() {
    FDownloadTaskIterator outitr;
    auto internalItr = std::make_unique<FIterator>(this);
    internalItr->Itr = Files.end();
    outitr.itr = std::move(internalItr);
    return outitr;
}

DownloadTaskHandle_t FDownloader::AddTask(std::u8string_view url, FCharBuffer& contentBuf)
{
    std::error_code ec;
    FDownloadFile* df = new FDownloadFile(ConvertU8ViewToString(url), contentBuf);
    return AddTask(df,ec);
}


DownloadTaskHandle_t FDownloader::AddTask(std::u8string_view url, std::u8string_view path)
{
    std::error_code ec;
    FDownloadFile* df = new FDownloadFile(ConvertU8ViewToString(url), path);
    return AddTask(df,ec);
}

void FDownloader::LoadDiskTask(std::u8string_view pathStr)
{
    auto& pathBuf = *FPathBuf::GetThreadSingleton();
    pathBuf.SetPath(pathStr);
    DirUtil::IterateDir(pathBuf,
        [this, pathStr](DirEntry_t& entry)->bool {
            std::error_code ec;
            auto& pathBuf = *entry.pPathBuf;
            LoadDiskDataFile(pathBuf, ec);
            if (ec) {
                if (ec != std::make_error_code(std::errc::invalid_argument)) {
                    return false;
                }
            }
            return true;
        },
        1);
}

void FDownloader::CancelTask(DownloadTaskHandle_t handle)
{
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return;
    }
    auto& pfile = itr->second;
    if (pfile->Status == EFileTaskStatus::Finished) {
        // Already completed: Tick removes it, do not resurrect it into Cancelling.
        return;
    }
    pfile->Status = EFileTaskStatus::Cancelling;
    // Abort in-flight HTTP transfers right away instead of waiting for them to finish.
    for (auto& [Req, Chunk] : pfile->Requests) {
        if (Req) {
            Req->CancelRequest();
        }
    }
}

bool FDownloader::RegisterDownloadProgressDelegate(DownloadTaskHandle_t handle, FDownloadProgressDelegate Delegate)
{
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return false;
    }
    itr->second->DownloadProgressDelegate = Delegate;
    return true;
}

bool FDownloader::RegisterDownloadFinishedDelegate(DownloadTaskHandle_t handle, FDownloadFinishedDelegate Delegate)
{
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return false;
    }
    itr->second->DownloadFinishedDelegate = Delegate;
    return true;
}

bool FDownloader::RegisterGetFileInfoDelegate(DownloadTaskHandle_t handle, FGetFileInfoDelegate Delegate)
{
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return false;
    }
    itr->second->GetFileInfoDelegate = Delegate;
    return true;
}

std::shared_ptr<TaskStatus_t> FDownloader::GetTaskStatus(DownloadTaskHandle_t handle) {
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return nullptr;
    }

    auto& pfile = itr->second;
    return GetTaskStatus(pfile);

}

std::shared_ptr<DownloadFileInfo> FDownloader::GetTaskInfo(DownloadTaskHandle_t handle)
{
    auto itr = Files.find(handle);
    if (itr == Files.end()) {
        return nullptr;
    }

    auto& pfile = itr->second;
    return GetTaskInfo(pfile);
}

void FDownloader::Tick(float delSec)
{
    auto& HttpManager = *pHttpManager;
    TransferBuf();
    for (auto itr = RequireRemoveFiles.begin(); itr != RequireRemoveFiles.end(); std::advance(itr, 1)) {
        auto fileItr=Files.find(*itr);
        if (fileItr == Files.end()) {
            continue;
        }
        FilePathView.erase(ConvertViewToU8View( fileItr->second->Path));
        Files.erase(fileItr);
    }
    RequireRemoveFiles.clear();
    for (auto& [handle, pfile] : Files) {
        switch (pfile->Status) {
        case EFileTaskStatus::Cancelling: {
            // Waiting to exit: no new requests. Two things must go quiet first:
            //  - InBufChunks: chunks still sitting in a FDownloadBuf, TickIO writes their Content
            //    on the Io thread and would otherwise touch a buffer the resumed coroutine frees.
            //  - Requests: HTTP requests still in flight. The no-content-length path writes
            //    Content directly from the Io-thread receive callback, so the file may only
            //    complete once that request is really stopped.
            if (pfile->InBufChunks.load(std::memory_order_acquire) == 0 && pfile->Requests.empty())
            {
                auto Delegate = std::move(pfile->DownloadFinishedDelegate);
                pfile->DownloadFinishedDelegate = nullptr;
                if (Delegate) {
                    Delegate(DownloadTaskHandle(handle), EDownloadCode::CANCELLED);
                }
                RequireRemoveFiles.insert(handle);
            }
            break;
        }
        case EFileTaskStatus::Idle: {
            auto preq = HttpManager.NewRequest();
            preq->SetURL(pfile->URL);
            if (IsNotUrlEncoded(ConvertViewToU8View(pfile->URL))) {
                preq->SetNeedURLEncode(true);
            }
            preq->SetVerb(VERB_HEAD);
            preq->SetHeader("user-agent", "Downloader");
            preq->SetHeader("referer", preq->GetURL());
            auto pweakFile = pfile->weak_from_this();
            preq->OnProcessRequestComplete() =
                [this, pweakFile, handle](HttpRequestPtr req, HttpResponsePtr rep, bool res) {
                auto pfile = pweakFile.lock();
                if (!pfile) {
                    return;
                }
                pfile->Requests.erase(req);
                if (pfile->Status != EFileTaskStatus::Init) {
                    // Cancelled (Cancelling) or already finished while this HEAD was in flight:
                    // leave the file alone, Cancelling reports CANCELLED once it is quiet.
                    return;
                }
                if (!res) {
                    if (req->GetStatus() == EHttpRequestStatus::Cancelled) {
                        return;   // user cancellation, not a server error
                    }
                    pfile->Finish(EDownloadCode::SERVER_ERROR, "net error");
                    return;
                }
                if (rep->GetContentLength() == 0) {
                    pfile->Finish(EDownloadCode::SERVER_ERROR, "net error");
                    return;
                }
                if (rep->GetResponseCode()<200|| rep->GetResponseCode()>=300) {
                    pfile->Finish(EDownloadCode::SERVER_ERROR, "net error");
                    return;
                }
                pfile->SetFileSize(rep->GetContentLength());
                pfile->URL = rep->GetURL();

                auto str = std::string(rep->GetHeader("content-disposition"));
                if (!str.empty()) {
                    try {
                        std::regex filename_reg(
                            R"_(^[^]*filename="([^\/?#\"]+)"[^]*)_",
                            std::regex::ECMAScript
                        );
                        std::smatch match_result;
                        if (!std::regex_match(str, match_result, filename_reg)) {
                            SIMPLELOG_LOGGER_ERROR(nullptr, "filename parse error");
                            pfile->Finish(EDownloadCode::SERVER_ERROR, "filename parse error");
                            return;
                        }
                        if (pfile->UpdateOnlineFilename(match_result[1].str())) {
                            auto outhandle = InsertFilePath(ConvertViewToU8View(pfile->Path), handle);
                            if (outhandle != handle) {
                                pfile->Finish(EDownloadCode::FILE_EXIST, "filename exist");
                                return;
                            }
                        }
                    }
                    catch (std::exception& ex) {
                        SIMPLELOG_LOGGER_ERROR(nullptr, "{}", ex.what());
                        pfile->Finish(EDownloadCode::SERVER_ERROR, "regex exception");
                        return;
                    }
                }
                else {
                    ParsedURL_t parseRes;
                    ParseUrl(pfile->URL, parseRes);
                    if (pfile->UpdateOnlineFilename(std::filesystem::path(parseRes.outPath).filename().string())) {
                        auto outhandle = InsertFilePath(ConvertViewToU8View(pfile->Path), handle);
                        if (outhandle != handle) {
                            pfile->Finish(EDownloadCode::FILE_EXIST, "filename exist");
                            return;
                        }
                    }
                }

                if (pfile->GetFileInfoDelegate) {
                    pfile->GetFileInfoDelegate(handle, GetTaskInfo(pfile));
                }
                if (pfile->Status != EFileTaskStatus::Init) {
                    return;
                }

                if (!pfile->Content) {
                    auto& pathBuf = *FPathBuf::GetThreadSingleton();
                    pathBuf.SetPath(ConvertViewToU8View( pfile->Path));
                    if (DirUtil::IsExist(pathBuf)) {
                        pfile->Finish(EDownloadCode::FILE_EXIST, "file exist");
                        return;
                    }
                }
                if (pfile->Size > 0) {
                    pfile->SetStatus(EFileTaskStatus::DownloadChunk);
                    pfile->SaveRecoveryInfo();
                }
                else {
                    pfile->SetStatus(EFileTaskStatus::Download);
                    StartDownloadWithoutContentLength(pfile);
                }
                };
            HttpManager.ProcessRequest(preq);
            // Tracked so CancelTask() aborts it and the Cancelling gate waits for its completion.
            pfile->Requests.try_emplace(preq, nullptr);
            pfile->SetStatus(EFileTaskStatus::Init);
            break;
        }
        case EFileTaskStatus::DownloadChunk: {
            while (true) {
                if (pfile->DownloadProgressDelegate) {
                    if (pfile->bTriggerProgressCB.exchange(false)) {
                        pfile->DownloadProgressDelegate(handle, GetTaskStatus(pfile));
                    }
                }
                if (pfile->DownloadSize == pfile->Size) {
                    pfile->Finish(EDownloadCode::OK);
                }
                if (pfile->IsAllChunkInDownload()) {
                    break;
                }
                if (pfile->Requests.size() >= ParallelChunkPerFile) {
                    break;
                }
                auto pchunk = pfile->GetNotDownloadFilechunk();
                if (!pchunk) {
                    SIMPLELOG_LOGGER_ERROR(nullptr, "Downloader GetNotDownloadFilechunk Error");
                    break;
                }
                std::shared_ptr<FDownloadBuf> buf;
                buf = InsertInBuf(pchunk);
                if (!buf) {
                    pfile->RevertDownloadFilechunk(pchunk->ChunkIndex);
                    break;
                }

                auto req = HttpManager.NewRequest();
                req->SetURL(pfile->URL);
                req->SetVerb(VERB_GET);
                req->SetHeader("user-agent", "Downloader");
                auto range = pchunk->GetRange();
                req->SetRange(range.first, range.second - 1);
                req->GetResponse()->SetContentBuf(pchunk->BufCursor, pchunk->GetChunkSize());
                std::weak_ptr<file_chunk_t> pweakChunk = pchunk;
                req->OnRequestProgress() = [pweakChunk](HttpRequestPtr req, int64_t oldSize, int64_t newSize, int64_t totalSize) {
                    auto pchunk = pweakChunk.lock();
                    if (!pchunk) {
                        return;
                    }
                    pchunk->DownloadSize = newSize;
                    };
                req->OnProcessRequestComplete() = [pfile](HttpRequestPtr req, HttpResponsePtr resp, bool res) {
                    auto itr = pfile->Requests.find(req);
                    if (itr == pfile->Requests.end()) {
                        return;
                    }
                    auto [_, pchunk] = *itr;
                    pfile->Requests.erase(itr);
                    if (!res) {
                        pchunk->File->RevertDownloadFilechunk(pchunk->ChunkIndex);
                        pchunk->Buf->RemoveChunk(pchunk);
                        return;
                    }
                    if (resp->GetContentBytesRead() != pchunk->GetChunkSize()) {
                        pchunk->File->RevertDownloadFilechunk(pchunk->ChunkIndex);
                        pchunk->Buf->RemoveChunk(pchunk);
                        SIMPLELOG_LOGGER_ERROR(nullptr, "Downloaded size not equal range");
                        return;
                    }
                    req->OnRequestProgress() = nullptr;
                    pchunk->DownloadSize = resp->GetContentBytesRead();
                    };
                HttpManager.ProcessRequest(req);
                pfile->Requests.try_emplace(req, pchunk);
            }

            break;

        }
        case EFileTaskStatus::Download: {
            break;
        }
        case EFileTaskStatus::Finished: {
            if (pfile->DownloadFinishedDelegate) {
                pfile->DownloadFinishedDelegate(DownloadTaskHandle(handle), pfile->Code);
                pfile->DownloadFinishedDelegate = nullptr;
            }
            RequireRemoveFiles.insert(handle);
            break;
        }
        }
    }
}


void FDownloader::TickIO(float delSec)
{
    do {
        auto count = BufInIO.try_dequeue_bulk(BufInIOBuf, BUF_NUM);
        if (count == 0) {
            break;
        }
        for (int i = 0; i < count; i++) {
            auto& buf = BufInIOBuf[i];
            for (auto itr = buf->ChunkList.begin(); itr != buf->ChunkList.end();) {
                auto const& chunk = *itr;
                auto& pFile = chunk->File;
                if (pFile->SaveDate(chunk) == chunk->GetChunkSize()) {
                    pFile->CompleteChunk(chunk);
                    pFile->SaveRecoveryInfo();
                    pFile->InBufChunks.fetch_sub(1, std::memory_order_release);
                    itr = buf->ChunkList.erase(itr);
                }
                else {
                    SIMPLELOG_LOGGER_ERROR(nullptr, "Downloader SavaDate Error");
                    std::advance(itr, 1);  // keep in ChunkList -> TransferBuf fails the file on main
                }
            }
            BufIOComplete.enqueue(buf);
        }

    } while (true);
}

std::pair<uint64_t, uint64_t> file_chunk_t::GetRange()
{
    auto begin = int64_t(DOWNLOAD_FILE_CHUNK_SIZE) * ChunkIndex;
    auto end = begin + DOWNLOAD_FILE_CHUNK_SIZE;
    auto filesize = File->Size.load();
    return std::pair(begin, std::min(end, filesize));
}
