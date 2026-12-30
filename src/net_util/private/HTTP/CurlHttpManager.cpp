#include "HTTP/HttpManager.h"
#include "HTTP/CurlHttpManager.h"
#include "HTTP/CurlHttpRequest.h"
#include <CharBuffer.h>

#include <uri.h>
#include <LoggerHelper.h>
#include <string>
#include <regex>
#include <cassert>
constexpr char CURL_HTTP_MANAGER_NAME[] = "Curl";

volatile static TNamedClassAutoRegister_t<FCurlHttpManager> NamedClassAutoRegister(CURL_HTTP_MANAGER_NAME);

FCurlHttpManager::CurlRequestOptions_t FCurlHttpManager::CurlRequestOptions;
FCurlHttpManager::FCurlHttpManager()
{
    CURLcode code = curl_global_init(CURL_GLOBAL_ALL);
    if (code != CURLcode::CURLE_OK) {
        return;
    }

    MultiHandle = curl_multi_init();
    if (!MultiHandle) {
        return;
    }
    ShareHandle = curl_share_init();
    if (!ShareHandle)
    {
        SIMPLELOG_LOGGER_ERROR(nullptr, "Could not initialize libcurl share handle!");
        return;
    }
    curl_share_setopt(ShareHandle, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    curl_share_setopt(ShareHandle, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(ShareHandle, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);

    CurlState = READY;
}

HttpRequestPtr FCurlHttpManager::NewRequest()
{
    CurlHttpRequestPtr pCurlHttpRequest;
    FreeToUseRequests.try_dequeue(pCurlHttpRequest);
    if (pCurlHttpRequest) {
        return pCurlHttpRequest;
    }
    pCurlHttpRequest = std::shared_ptr<FCurlHttpRequest>(new FCurlHttpRequest(this));
    // Response object to handle data that comes back after starting this request
    pCurlHttpRequest->Response = std::make_shared<FCurlHttpResponse>(pCurlHttpRequest.get());
    return pCurlHttpRequest;
}

void FCurlHttpManager::FreeRequest(HttpRequestPtr req)
{
    auto ptr = std::dynamic_pointer_cast<FCurlHttpRequest>(req);
    ptr->Clear();
    FreeToUseRequests.enqueue(ptr);
}

bool FCurlHttpManager::ProcessRequest(HttpRequestPtr req)
{
    auto creq = std::dynamic_pointer_cast<FCurlHttpRequest>(req);
    if (!SetupLocalRequest(creq)) {
        return false;
    }

    auto ThreadedRequest = creq;
    if (!SetupRequest(ThreadedRequest))
    {
        SIMPLELOG_LOGGER_WARN(nullptr, "Could not set libcurl options for easy handle, processing HTTP request failed. Increase verbosity for additional information.");
        // No response since connection failed
        creq->Response = NULL;
        // Cleanup and call delegate
        FinishRequest(creq);
        return false;
    }

    SIMPLELOG_LOGGER_DEBUG(nullptr, "{}: threaded {}", (void*)creq.get(), (void*)ThreadedRequest.get());
    RunningRequests.enqueue(ThreadedRequest);
    SIMPLELOG_LOGGER_DEBUG(nullptr, "{}: request(easy handle : {}) has been added to threaded queue for processing", (void*)ThreadedRequest.get(), (void*)ThreadedRequest->EasyHandle);
    return true;
}

void FCurlHttpManager::Tick(float delSec)
{
    CurlDownloadProgress_t outProgress;
    while (RunningProgressList.try_dequeue(outProgress)) {
        auto creq = std::dynamic_pointer_cast<FCurlHttpRequest>(outProgress.HttpReq);
        if (creq->RequestID != outProgress.RequestID) {
            continue;
        }
        if (outProgress.HttpReq->OnRequestProgress()) {
            outProgress.HttpReq->OnRequestProgress()(outProgress.HttpReq, outProgress.OldSize, outProgress.NewSize, outProgress.HttpReq->GetResponse()->GetContentLength());
        }
    }
    do {
        CurlHttpRequestPtr out;
        if (!FinishedRequests.try_dequeue(out)) {
            break;
        }
        FinishRequest(out);
        WaitToFree.insert(out);
    } while (true);
    for (auto it = WaitToFree.begin(); it != WaitToFree.end(); ) {
        if ((*it).use_count() == 1) {
            {
                //for reuse 
                (*it)->Clear();
            }
            FreeToUseRequests.enqueue(*it);
            it = WaitToFree.erase(it);
        }
        else {
            it++;
        }
    }
}

void FCurlHttpManager::TickNetwork(float delSec)
{
    HttpThreadAddTask();
    // CancelRequest() (any thread) only sets bCancelRequested; the curl multi handle is owned
    // by this thread, so remove flagged easy handles here and deliver them as aborted.
    for (auto it = HandlesToRequests.begin(); it != HandlesToRequests.end(); ) {
        auto& creq = it->second;
        if (creq->bCancelRequested.load(std::memory_order_acquire)) {
            curl_multi_remove_handle(MultiHandle, creq->EasyHandle);
            creq->CurlAddToMultiResult = CURLM_OK;
            creq->bCompleted = true;
            creq->CurlCompletionResult = CURLE_ABORTED_BY_CALLBACK;
            FinishedRequests.enqueue(creq);
            it = HandlesToRequests.erase(it);
        }
        else {
            ++it;
        }
    }
    auto RunningThreadedRequestsNum = HandlesToRequests.size();
    if (RunningThreadedRequestsNum > 0)
    {
        int RunningRequestNum = -1;
        curl_multi_perform(MultiHandle, &RunningRequestNum);
        // read more info if number of requests changed or if there's zero running
        // (note that some requests might have never be "running" from libcurl's point of view)
        if (RunningRequestNum == 0 || RunningRequestNum != RunningThreadedRequestsNum)
        {
            for (;;)
            {
                int MsgsStillInQueue = 0;	// may use that to impose some upper limit we may spend in that loop
                CURLMsg* Message = curl_multi_info_read(MultiHandle, &MsgsStillInQueue);

                if (Message == NULL)
                {
                    break;
                }

                // find out which requests have completed
                if (Message->msg == CURLMSG_DONE)
                {
                    CURL* CompletedHandle = Message->easy_handle;
                    curl_multi_remove_handle(MultiHandle, CompletedHandle);

                    auto multiHandleItr = HandlesToRequests.find(CompletedHandle);
                    if (multiHandleItr != HandlesToRequests.end())
                    {
                        auto& [handle, CurlRequest] = *multiHandleItr;
                        CurlRequest->bCompleted = true;
                        CurlRequest->CurlCompletionResult = Message->data.result;
                        FinishedRequests.enqueue(CurlRequest);
                        SIMPLELOG_LOGGER_INFO(nullptr, "Request {} (easy handle:{}) has completed (code:{}) and has been marked as such", (void*)CurlRequest.get(), (void*)CompletedHandle, CurlRequest->GetResponse()->GetResponseCode());
                        HandlesToRequests.erase(multiHandleItr);
                    }
                    else
                    {
                        SIMPLELOG_LOGGER_ERROR(nullptr, "Could not find mapping for completed request (easy handle: {})", (void*)CompletedHandle);
                    }
                }
            }
        }
    }
}


size_t FCurlHttpManager::UploadCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, FCurlHttpRequest* creq)
{
    if (creq->bCancelRequested.load(std::memory_order_relaxed)) {
        return 0;   // abort the transfer
    }
    creq->LastServerRespondTime = std::chrono::steady_clock::now();

    size_t SizeToSend = creq->Content.Size() - creq->BytesSent;
    size_t SizeToSendThisTime = 0;

    if (SizeToSend != 0)
    {
        SizeToSendThisTime = std::min(SizeToSend, SizeInBlocks * BlockSizeInBytes);
        if (SizeToSendThisTime != 0)
        {
            // static cast just ensures that this is uint8* in fact
            memcpy(Ptr, creq->Content.Data() + creq->BytesSent, SizeToSendThisTime);
            creq->BytesSent += SizeToSendThisTime;
        }
    }
    SIMPLELOG_LOGGER_ERROR(nullptr, "{}: UploadCallback: {} bytes out of {} sent. (SizeInBlocks={}, BlockSizeInBytes={}, SizeToSend={}, SizeToSendThisTime={} (<-this will get returned from the callback))",
        (void*)creq, creq->BytesSent, creq->Content.Size(), SizeInBlocks, BlockSizeInBytes, SizeToSend, SizeToSendThisTime
    );
    return SizeToSendThisTime;
}

size_t FCurlHttpManager::ReceiveResponseHeaderCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, FCurlHttpRequest* creq)
{
    if (creq->bCancelRequested.load(std::memory_order_relaxed)) {
        return 0;   // abort the transfer
    }
    auto cresp = creq->Response;
    if (cresp.get())
    {
        creq->LastServerRespondTime = std::chrono::steady_clock::now();

        uint32_t HeaderSize = SizeInBlocks * BlockSizeInBytes;
        if (HeaderSize > 0 && HeaderSize <= CURL_MAX_HTTP_HEADER)
        {
            std::string Header(static_cast<const char*>(Ptr), HeaderSize);
            while (!Header.empty() && (Header.back() == '\r' || Header.back() == '\n'))
            {
                Header.pop_back();
            }


            //SIMPLELOG_LOGGER_INFO(nullptr, "ReceiveResponseHeaderCallback {}: Received response header '{}'.", (void*)cresp.get(), Header);
            std::string HeaderKey, HeaderValue;
            auto i = Header.find(":");
            if (i != std::string::npos)
            {
                HeaderKey = Header.substr(0, i);
                std::transform(HeaderKey.begin(), HeaderKey.end(), HeaderKey.begin(),
                    [](unsigned char c) { return std::tolower(c); });

                HeaderValue = Header.substr(i + 1, Header.size());
                auto vStart = HeaderValue.find_first_not_of(" \t");
                auto vEnd = HeaderValue.find_last_not_of(" \t");
                if (vStart != std::string::npos)
                {
                    HeaderValue = HeaderValue.substr(vStart, vEnd - vStart + 1);
                }
                else
                {
                    HeaderValue.clear();
                }
                auto itr = cresp->Headers.find(HeaderKey);
                if (itr != cresp->Headers.end()) {
                    cresp->Headers[HeaderKey].append(", ");
                    cresp->Headers[HeaderKey].append(HeaderValue);
                }
                else {
                    cresp->Headers[HeaderKey] = HeaderValue;
                }

                //Store the content length so OnRequestProgress() delegates have something to work with
                if (HeaderKey == "content-length")
                {
                    cresp->ContentLength = std::atoi(HeaderValue.c_str());
                }
            }
            else {
                cresp->Headers[Header] = "";
            }
            return HeaderSize;
        }
        else
        {
            SIMPLELOG_LOGGER_WARN(nullptr, "{}: Could not process response header for request - header size ({}) is invalid.", (void*)cresp.get(), HeaderSize);
        }
    }
    else
    {
        SIMPLELOG_LOGGER_WARN(nullptr, "{}:  Could not download response header for request - response not valid.", (void*)cresp.get());
    }

    return 0;
}

size_t FCurlHttpManager::ReceiveResponseBodyCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, FCurlHttpRequest* creq)
{
    if (creq->bCancelRequested.load(std::memory_order_relaxed)) {
        return 0;   // abort the transfer
    }
    auto Response = creq->Response;

    if (!Response.get())
    {
        SIMPLELOG_LOGGER_WARN(nullptr, "{}: Could not download response data for request - response not valid.", (void*)Response.get());
        return 0;
    }
    creq->LastServerRespondTime = std::chrono::steady_clock::now();

    int64_t SizeToDownload = SizeInBlocks * BlockSizeInBytes;

    //SIMPLELOG_LOGGER_INFO(nullptr, "ReceiveResponseBodyCallback {}: {} bytes out of {} received. (SizeInBlocks={}, BlockSizeInBytes={}, Response->TotalBytesRead={}, Response->GetContentLength()={}, SizeToDownload={} (<-this will get returned from the callback))",
    //    (void*)Response.get(), Response->TotalBytesRead + SizeToDownload, Response->GetContentLength(),
    //    SizeInBlocks, BlockSizeInBytes, Response->GetContentBytesRead(), Response->GetContentLength(), SizeToDownload
    //);

    // note that we can be passed 0 bytes if file transmitted has 0 length
    if (SizeToDownload <= 0)
    {
        return 0;
    }
    if (creq->bEnableRespContent) {
        auto oldsize = Response->GetContentBytesRead();
        Response->ContentAppend((char*)Ptr, SizeToDownload);
        CurlDownloadProgress_t progress;
        progress.NewSize = Response->TotalBytesRead;
        progress.OldSize = oldsize;
        progress.HttpReq = creq->shared_from_this();
        progress.RequestID = creq->RequestID;
        RunningProgressList.enqueue(std::move(progress));
    }
    else {
        int64_t oldSize = Response->TotalBytesRead.load();
        int64_t newSize = oldSize + SizeToDownload;
        Response->TotalBytesRead = newSize;
        creq->OnHttpThreadRespContentReceive()(creq->shared_from_this(), oldSize, newSize, Ptr, SizeToDownload);
    }
    return SizeToDownload;
}

size_t FCurlHttpManager::StaticUploadCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, void* UserData)
{
    FCurlHttpRequest* creq = (FCurlHttpRequest*)UserData;
    return creq->Manager->UploadCallback(Ptr, SizeInBlocks, BlockSizeInBytes, creq);
}

size_t FCurlHttpManager::StaticReceiveResponseHeaderCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, void* UserData)
{
    FCurlHttpRequest* creq = (FCurlHttpRequest*)UserData;
    return creq->Manager->ReceiveResponseHeaderCallback(Ptr, SizeInBlocks, BlockSizeInBytes, creq);
}

size_t FCurlHttpManager::StaticReceiveResponseBodyCallback(void* Ptr, size_t SizeInBlocks, size_t BlockSizeInBytes, void* UserData)
{
    FCurlHttpRequest* creq = (FCurlHttpRequest*)UserData;
    return creq->Manager->ReceiveResponseBodyCallback(Ptr, SizeInBlocks, BlockSizeInBytes, creq);
}

size_t FCurlHttpManager::StaticMimeReadCallback(char* buffer, size_t size, size_t nitems, void* arg)
{
    FCurlHttpRequest::MimeCallbackData_t* data = (FCurlHttpRequest::MimeCallbackData_t*)arg;
    auto totalSize = size * nitems;
    return data->MimePart->ReadFunc(buffer, totalSize);
}

int FCurlHttpManager::StaticMimeSeekCallback(void* arg, curl_off_t offset, int origin)
{
    FCurlHttpRequest::MimeCallbackData_t* data = (FCurlHttpRequest::MimeCallbackData_t*)arg;
    if (!data->MimePart->SeekFunc) {
        return CURL_SEEKFUNC_CANTSEEK;
    }
    return data->MimePart->SeekFunc(offset, origin);
}

void FCurlHttpManager::StaticMimeFreeCallback(void* arg)
{
    FCurlHttpRequest::MimeCallbackData_t* data = (FCurlHttpRequest::MimeCallbackData_t*)arg;
    if (!data->MimePart->FreeFunc) {
        return;
    }
    data->MimePart->FreeFunc();
}

void FCurlHttpManager::HttpThreadAddTask()
{
    CurlHttpRequestPtr out;
    while (RunningRequests.try_dequeue(out)) {
        CURLMcode AddResult = curl_multi_add_handle(MultiHandle, out->EasyHandle);
        out->CurlAddToMultiResult = AddResult;
        if (AddResult != CURLM_OK)
        {
            SIMPLELOG_LOGGER_WARN(nullptr, "Failed to add easy handle {} to multi handle with code {}", out->EasyHandle, (int)AddResult);
            // Not retryable: BAD_HANDLE means the multi handle was never created, BAD_EASY_HANDLE
            // means this easy handle is already owned by a multi handle (ownership bug - each one
            // is added once and removed before reuse), OUT_OF_MEMORY / INTERNAL_ERROR are
            // process-level. No transfer can resume from here, so it is a hard error.
            assert((!MultiHandle || !out->EasyHandle) && "curl_multi_add_handle failed on valid handles");
            // Still deliver a completion: every waiter (FDownloader::CancelTask quiescence, the
            // request/chunk shared_ptr cycle) depends on the request always finishing.
            out->bCompleted = true;
            out->CurlCompletionResult = CURLE_FAILED_INIT;
            FinishedRequests.enqueue(out);
        }
        else {
            HandlesToRequests[out->EasyHandle] = out;
        }
    }
}

bool FCurlHttpManager::SetupLocalRequest(CurlHttpRequestPtr creq)
{
    // Mark as in-flight to prevent overlapped requests using the same object
    creq->CompletionStatus = EHttpRequestStatus::Processing;
    if (creq->URL.empty()) {
        if (!creq->GenerateURL()) {
            return false;
        }
    }
    else if(creq->bNeedURLEncode){
        ParsedURL_t urlRes;
        ParseUrl(creq->URL,urlRes);
        creq->SetScheme(urlRes.outScheme);
        creq->SetHost(urlRes.outAuthority);
        creq->SetPath(urlRes.outPath);
        uint32_t port;
        std::from_chars(urlRes.outPort.data(), urlRes.outPort.data() + urlRes.outPort.size(),port);
        creq->SetPortNum(port);
        for (auto& [key,value] : urlRes.outQuery) {
            creq->SetQuery(key,value);
        }
        if (!creq->GenerateURL()) {
            return false;
        }
    }
    creq->RequestID = RequestIDCounter.fetch_add(1);
    creq->RequestStartTime = std::chrono::steady_clock::now();
    return true;
}

bool FCurlHttpManager::SetupRequest(CurlHttpRequestPtr creq)
{
    InitRequest(creq);
    auto CurlAddToMultiResult = CURLM_OK;

    if (!creq->Mime) {
        creq->Mime = curl_mime_init(creq->EasyHandle);
    }
    // default no verb to a GET
    if (creq->Verb.empty())
    {
        creq->Verb = "GET";
    }

    SIMPLELOG_LOGGER_INFO(nullptr, "{}: URL='{}'", (void*)creq.get(), creq->GetURL());
    //SIMPLELOG_LOGGER_INFO(nullptr, "{}: Verb='{}'", (void*)creq.get(), creq->GetVerb());
    //SIMPLELOG_LOGGER_INFO(nullptr, "{}: Payload size= {}", (void*)creq.get(), creq->GetContentLength());


    if (creq->URL.empty())
    {
        SIMPLELOG_LOGGER_INFO(nullptr, "{}: Cannot process HTTP request: URL is empty", (void*)creq.get());
        return false;
    }
    curl_easy_setopt(creq->EasyHandle, CURLOPT_URL, creq->URL.c_str());
    curl_easy_setopt(creq->EasyHandle, CURLOPT_CUSTOMREQUEST, creq->Verb.c_str());
    // set up verb (note that Verb is expected to be uppercase only)
    if (creq->Verb == VERB_POST)
    {
        auto& AllMime = creq->GetAllMime();
        const int32_t NumAllMime = AllMime.size();
        if (NumAllMime) {
            for (int32_t Idx = 0; Idx < NumAllMime; ++Idx)
            {
                auto& mime = AllMime[Idx];
                curl_mimepart* part;
                SIMPLELOG_LOGGER_DEBUG(nullptr, "{}: MineName='{}'", (void*)creq.get(), mime.Name);

                part = curl_mime_addpart(creq->Mime);
                curl_mime_name(part, mime.Name.c_str());
                if (!mime.Data.empty()) {
                    if (!mime.FileName.empty()) {
                        curl_mime_filename(part, mime.FileName.c_str());
                    }
                    curl_mime_data(part, mime.Data.c_str(), mime.Data.size());
                }
                else if (mime.ReadFunc) {
                    if (!mime.FileName.empty()) {
                        curl_mime_filename(part, mime.FileName.c_str());
                    }
                    auto& MimeCallbackDate = creq->MimeCallbackDateList.emplace_back();
                    MimeCallbackDate.MimePart = &mime;
                    MimeCallbackDate.Req = creq.get();
                    curl_mime_data_cb(part, mime.ReadSize,
                        &FCurlHttpManager::StaticMimeReadCallback,
                        &FCurlHttpManager::StaticMimeSeekCallback,
                        &FCurlHttpManager::StaticMimeFreeCallback,
                        &MimeCallbackDate
                    );
                    
                }
                else {
                    curl_mime_filedata(part, mime.FileName.c_str());
                }

            }
            curl_easy_setopt(creq->EasyHandle, CURLOPT_MIMEPOST, creq->Mime);
        }
        else {
            curl_easy_setopt(creq->EasyHandle, CURLOPT_POST, 1L);
            curl_easy_setopt(creq->EasyHandle, CURLOPT_POSTFIELDS, creq->Content.Data());
            curl_easy_setopt(creq->EasyHandle, CURLOPT_POSTFIELDSIZE, creq->Content.Size());
            // content-length should be present https://www.rfc-editor.org/rfc/rfc9110.html#name-content-length
            if (creq->GetHeader("content-length").empty())
            {
                creq->SetHeader("content-length", std::to_string(creq->Content.Size()));
            }
        }
    }
    else if (creq->Verb == VERB_PUT)
    {
        curl_easy_setopt(creq->EasyHandle, CURLOPT_UPLOAD, 1L);
        // this pointer will be passed to read function
        curl_easy_setopt(creq->EasyHandle, CURLOPT_READDATA, creq.get());
        curl_easy_setopt(creq->EasyHandle, CURLOPT_READFUNCTION, FCurlHttpManager::StaticUploadCallback);
        curl_easy_setopt(creq->EasyHandle, CURLOPT_INFILESIZE, creq->Content.Size());

        // reset the counter
        creq->BytesSent = 0;
    }
    else if (creq->Verb == VERB_GET)
    {
        // technically might not be needed unless we reuse the handles
        curl_easy_setopt(creq->EasyHandle, CURLOPT_HTTPGET, 1L);
    }
    else if (creq->Verb == VERB_HEAD)
    {
        curl_easy_setopt(creq->EasyHandle, CURLOPT_NOBODY, 1L);
        //CURLOPT_HEADER  header would return by body callback(StaticReceiveResponseBodyCallback)
        //curl_setopt(creq->EasyHandle, CURLOPT_HEADER, 1);
    }
    else if (creq->Verb == VERB_DELETE)
    {
        curl_easy_setopt(creq->EasyHandle, CURLOPT_CUSTOMREQUEST, creq->Verb.c_str());
        curl_easy_setopt(creq->EasyHandle, CURLOPT_POSTFIELDS, creq->Content.Data());
        curl_easy_setopt(creq->EasyHandle, CURLOPT_POSTFIELDSIZE, creq->Content.Size());
    }
    else
    {
        SIMPLELOG_LOGGER_ERROR(nullptr, "Unsupported verb '{}', can be perhaps added with CURLOPT_CUSTOMREQUEST", creq->Verb);
    }

    // set up header function to receive response headers
    curl_easy_setopt(creq->EasyHandle, CURLOPT_HEADERDATA, creq.get());
    curl_easy_setopt(creq->EasyHandle, CURLOPT_HEADERFUNCTION, FCurlHttpManager::StaticReceiveResponseHeaderCallback);

    // set up write function to receive response payload
    curl_easy_setopt(creq->EasyHandle, CURLOPT_WRITEDATA, creq.get());
    curl_easy_setopt(creq->EasyHandle, CURLOPT_WRITEFUNCTION, FCurlHttpManager::StaticReceiveResponseBodyCallback);

    // set up headers
    if (creq->GetHeader("user-agent").empty())
    {
        creq->SetHeader("user-agent", GetDefaultUserAgent());
    }

    // Add "Pragma: no-cache" to mimic WinInet behavior
    if (creq->GetHeader("pragma").empty())
    {
        creq->SetHeader("pragma", "no-cache");
    }

    // Remove "Expect: 100-continue" since this is supposed to cause problematic behavior on Amazon ELB (and WinInet doesn't send that either)
    // (also see http://www.iandennismiller.com/posts/curl-http1-1-100-continue-and-multipartform-data-post.html , http://the-stickman.com/web-development/php-and-curl-disabling-100-continue-header/ )
    if (creq->GetHeader("expect").empty())
    {
        creq->SetHeader("expect", "");
    }

    std::vector<std::string> AllHeaders = creq->GetAllHeaders();
    const int32_t NumAllHeaders = AllHeaders.size();
    for (int32_t Idx = 0; Idx < NumAllHeaders; ++Idx)
    {
        SIMPLELOG_LOGGER_DEBUG(nullptr, "{}: Header='{}'", (void*)creq.get(), AllHeaders[Idx]);

        creq->HeaderList = curl_slist_append(creq->HeaderList, AllHeaders[Idx].c_str());
    }

    if (creq->HeaderList)
    {
        curl_easy_setopt(creq->EasyHandle, CURLOPT_HTTPHEADER, creq->HeaderList);
    }

    if (creq->Ranges.size()) {
        FCharBuffer buf;
        for (auto& range : creq->Ranges) {
            if (range.second == InfiniteRange) {
                buf.FormatAppend("%llu-", range.first);
            }
            else {
                buf.FormatAppend("%llu-%llu", range.first, range.second);
            }
            if (&range != &*creq->Ranges.rbegin()) {
                buf.FormatAppend(",");
            }
        }
        curl_easy_setopt(creq->EasyHandle, CURLOPT_RANGE, buf.CStr());
    }

    if (!creq->ProxyHost.empty())
    {
        curl_easy_setopt(creq->EasyHandle, CURLOPT_PROXYTYPE, creq->GetCURLProxyScheme());
        curl_easy_setopt(creq->EasyHandle, CURLOPT_PROXY, creq->ProxyHost.data());
        curl_easy_setopt(creq->EasyHandle, CURLOPT_PROXYPORT, creq->GetProxyPort());
    }
    return true;
}



bool FCurlHttpManager::InitRequest(CurlHttpRequestPtr creq)
{
    auto& EasyHandle = creq->EasyHandle;
    EasyHandle = curl_easy_init();
#ifdef _DEBUG
    // set debug functions (FIXME: find a way to do it only if LogHttp is >= Verbose)
    curl_easy_setopt(EasyHandle, CURLOPT_DEBUGDATA, creq.get());
    curl_easy_setopt(EasyHandle, CURLOPT_DEBUGFUNCTION, FCurlHttpRequest::StaticDebugCallback);
    curl_easy_setopt(EasyHandle, CURLOPT_VERBOSE, 1L);
#endif //  _DEBUG

    curl_easy_setopt(EasyHandle, CURLOPT_SHARE, GetShareHandle());

    curl_easy_setopt(EasyHandle, CURLOPT_USE_SSL, CURLUSESSL_ALL);

    // set certificate verification (disable to allow self-signed certificates)
    if (FCurlHttpManager::CurlRequestOptions.bVerifyPeer)
    {
        curl_easy_setopt(EasyHandle, CURLOPT_SSL_VERIFYPEER, 1L);
    }
    else
    {
        curl_easy_setopt(EasyHandle, CURLOPT_SSL_VERIFYPEER, 0L);
    }

    // allow http redirects to be followed
    curl_easy_setopt(EasyHandle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(EasyHandle, CURLOPT_MAXREDIRS, 5);

    // required for all multi-threaded handles
    curl_easy_setopt(EasyHandle, CURLOPT_NOSIGNAL, 1L);

    // associate with this just in case
    curl_easy_setopt(EasyHandle, CURLOPT_PRIVATE, this);

    if (FCurlHttpManager::CurlRequestOptions.bUseHttpProxy)
    {
        // guaranteed to be valid at this point
        curl_easy_setopt(EasyHandle, CURLOPT_PROXY, FCurlHttpManager::CurlRequestOptions.HttpProxyAddress.c_str());
    }

    if (FCurlHttpManager::CurlRequestOptions.bDontReuseConnections)
    {
        curl_easy_setopt(EasyHandle, CURLOPT_FORBID_REUSE, 1L);
    }

    if (FCurlHttpManager::CurlRequestOptions.CertBundlePath)
    {
        curl_easy_setopt(EasyHandle, CURLOPT_CAINFO, FCurlHttpManager::CurlRequestOptions.CertBundlePath);
    }
    else
    {
        //curl_easy_setopt(EasyHandle, CURLOPT_SSLCERTTYPE, "PEM");
#if WITH_SSL
        //curl_easy_setopt(EasyHandle, CURLOPT_SSL_CTX_FUNCTION, *sslctx_function);
#endif // #if WITH_SSL
    }
    return true;
}

void FCurlHttpManager::FinishRequest(CurlHttpRequestPtr creq)
{
    auto Response = creq->Response;
    if (creq->bCompleted)
    {
        if (Response.get())
        {
            Response->bSucceeded = (CURLE_OK == creq->CurlCompletionResult);

            // get the information
            long HttpCode = 0;
            if (!curl_easy_getinfo(creq->EasyHandle, CURLINFO_RESPONSE_CODE, &HttpCode))
            {
                Response->HttpCode = HttpCode;
            }

            curl_off_t ContentLengthDownload;
            if (!curl_easy_getinfo(creq->EasyHandle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &ContentLengthDownload))
            {
                Response->ContentLength = ContentLengthDownload;
            }

            char* url = NULL;
            if (curl_easy_getinfo(creq->EasyHandle, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK)
            {
                Response->EffectiveUrl = url;
            }
        }
    }

    // if just finished, mark as stopped async processing
    if (Response.get())
    {
        Response->bIsReady = true;
    }

    if (Response.get() &&
        Response->bSucceeded)
    {
        const bool bDebugServerResponse = Response->GetResponseCode() >= 500 && Response->GetResponseCode() <= 503;

        //// log info about error responses to identify failed downloads
        //if (UE_LOG_ACTIVE(LogHttp, Verbose) ||
        //	bDebugServerResponse)
        //{
        //	if (bDebugServerResponse)
        //	{
        //		UE_LOG(LogHttp, Warning, TEXT("%p: request has been successfully processed. URL: %s, HTTP code: %d, content length: %d, actual payload size: %d"),
        //			this, *GetURL(), Response->HttpCode, Response->ContentLength, Response->Payload.Num());
        //	}
        //	else
        //	{
        //		UE_LOG(LogHttp, Verbose, TEXT("%p: request has been successfully processed. URL: %s, HTTP code: %d, content length: %d, actual payload size: %d"),
        //			this, *GetURL(), Response->HttpCode, Response->ContentLength, Response->Payload.Num());
        //	}

        //	TArray<FString> AllHeaders = Response->GetAllHeaders();
        //	for (TArray<FString>::TConstIterator It(AllHeaders); It; ++It)
        //	{
        //		const FString& HeaderStr = *It;
        //		if (!HeaderStr.StartsWith(TEXT("Authorization")) && !HeaderStr.StartsWith(TEXT("Set-Cookie")))
        //		{
        //			if (bDebugServerResponse)
        //			{
        //				UE_LOG(LogHttp, Warning, TEXT("%p Response Header %s"), this, *HeaderStr);
        //			}
        //			else
        //			{
        //				UE_LOG(LogHttp, Verbose, TEXT("%p Response Header %s"), this, *HeaderStr);
        //			}
        //		}
        //	}
        //}


        // Mark last request attempt as completed successfully
        creq->CompletionStatus = EHttpRequestStatus::Succeeded;
        // Call delegate with valid request/response objects
        if (creq->HttpRequestCompleteDelegate) {
            creq->HttpRequestCompleteDelegate(creq, Response, true);
        }
    }
    else
    {
        if (creq->CurlAddToMultiResult != CURLM_OK)
        {
            SIMPLELOG_LOGGER_WARN(nullptr, "{}: request failed, libcurl multi error: {} ({})", (void*)creq.get(), (void*)creq->CurlAddToMultiResult, curl_multi_strerror(creq->CurlAddToMultiResult));
        }
        else
        {
            SIMPLELOG_LOGGER_WARN(nullptr, "{}: request failed, libcurl error: {} ({})", (void*)creq.get(), (void*)creq->CurlCompletionResult, curl_easy_strerror(creq->CurlCompletionResult));
        }



        // Mark last request attempt as completed but failed
        switch (creq->CurlCompletionResult)
        {
        case CURLE_COULDNT_CONNECT:
        case CURLE_COULDNT_RESOLVE_PROXY:
        case CURLE_COULDNT_RESOLVE_HOST:
            // report these as connection errors (safe to retry)
            creq->CompletionStatus = EHttpRequestStatus::NetError;
            break;
        default:
            creq->CompletionStatus = EHttpRequestStatus::Failed;
        }
        if (creq->bCancelRequested.load(std::memory_order_relaxed)) {
            // CancelRequest() aborted the transfer: report it as a user cancellation so the
            // caller does not store a server/connection error for it.
            creq->CompletionStatus = EHttpRequestStatus::Cancelled;
        }
        // No response since connection failed
        Response = NULL;

        // Call delegate with failure
        if (creq->HttpRequestCompleteDelegate) {
            creq->HttpRequestCompleteDelegate(creq, nullptr, false);
        }
    }
    if (creq->EasyHandle)
    {
        // cleanup the handle first (that order is used in howtos)
        curl_easy_cleanup(creq->EasyHandle);
        creq->EasyHandle = nullptr;
        // destroy headers list
        if (creq->HeaderList)
        {
            curl_slist_free_all(creq->HeaderList);
            creq->HeaderList = nullptr;
        }

        if (creq->Mime)
        {
            curl_mime_free(creq->Mime);
            creq->Mime = nullptr;
        }
    }
    creq->HttpRequestCompleteDelegate = nullptr;
}
