#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QMetaObject>
#include <QQueue>
#include <QSet>
#include <QTimer>
#include <QSemaphore>
#include <QThread>
#include <QMutexLocker>
#include <QThreadPool>
#include <QDirIterator>

#include "account-mgr.h"
#include "api/api-error.h"
#include "api/requests.h"
#include "seadrive-gui.h"
#include "utils/file-utils.h"
#include "utils/utils.h"

#include "thumbnail-service.h"

namespace {

// If a cached thumbnail is older than this time, we would re-request
// it from the server.
const int kThumbCacheValidSecs = 600;
// How often do we run the cache cleaner to purge expired thumb
// caches.
const int kThumbCacheCleanIntervalSecs = 300;

// Internal scheduling time to check if there is queued requests.
const int kScheduleIntervalSecs = 1;

bool isBasicThumbnailExtension(const QString &ext)
{
    static const QSet<QString> kBasicExtensions = {
        "png", "jpeg", "jpg", "ico", "bmp", "tif", "tiff", "gif", "pdf"
    };
    return kBasicExtensions.contains(ext);
}

bool canGenThumbnail(const Account &account, const QString &path)
{
    const QString ext = QFileInfo(path).suffix().toLower();
    if (ext.isEmpty()) {
        return false;
    }
    if (isBasicThumbnailExtension(ext)) {
        return true;
    }
    return account.serverInfo.supportedThumbnailExtensions.contains(ext);
}

class FileTimeComparator {
public:
    FileTimeComparator(const QFileInfo& info): finfo_(info) {
    }

    bool isOlderThan(qint64 threshold_secs) const {
        return finfo_.lastModified().secsTo(QDateTime::currentDateTime()) > threshold_secs;
    }
private:
    const QFileInfo finfo_;
};

} // namespace

struct ThumbnailWaiter {
    ThumbnailWaiter() : success(false) {}

    QSemaphore sem;
    bool success;
};

QAtomicInt ThumbnailRequest::idgen;

SINGLETON_IMPL(ThumbnailService)

ThumbnailService::ThumbnailService()
{
    cache_clean_timer_ = new QTimer(this);
    connect(cache_clean_timer_, SIGNAL(timeout()),
            this, SLOT(doCleanCache()));

    downloader_ = new ThumbnailDownloader();
    connect(downloader_,
            SIGNAL(requestFinished(const ThumbnailRequest &, bool)),
            this,
            SLOT(onRequestFinished(const ThumbnailRequest &, bool)));
}

ThumbnailRequest ThumbnailService::newRequest(const Account &account,
                                              const QString &repo_id,
                                              const QString &path,
                                              int size)
{
    ThumbnailRequest req;
    // `ThumbnailRequest::idgen` is a `QAtomicInt`, whose ++ operator
    // (or `fetchAndAddOrdered` function for Qt < 5.3) is overloaded
    // to be an atomic action. So no lock required for it, even if
    // this function could be called from diffrent threads
    // concurrently.
    req.id = ThumbnailRequest::idgen.fetchAndAddOrdered(1);
    req.account = account;
    req.repo_id = repo_id;
    req.path = path;
    req.size = size;
    req.cache_path = getCacheFilePath(repo_id, path, size);
    return req;
}


QString ThumbnailService::getCacheFilePath(const QString &repo_id,
                                           const QString &path,
                                           uint size)
{
    QString size_str = QString::number(size);
    return QDir(thumbnails_dir_)
        .filePath(::md5(repo_id + path) + "-" + size_str + ".png");
}

bool ThumbnailService::getThumbnailFromCache(const QString &repo_id,
                                             const QString &path,
                                             uint size,
                                             QString *file)
{
    QString cached_file = getCacheFilePath(repo_id, path, size);
    QFileInfo finfo(cached_file);
    if (!finfo.exists()) {
        return false;
    }

    // We only keep the cached thumbnail valid for a small period of
    // time (no more that a few minutes), because:
    // 1) For a file, its thumbnail cache key has no information of
    //    the file id (a.k.a version). So we keep the cache very short
    //    to avoid stale thumbnails in case the file changes.
    // 2) ThumbnailProvider maintains a cache for all the
    //    thumbnails, and it only re-request the thumbnail for a file
    //    when it detects a timestamp change for that file.
    //
    //  It is still necessary to have our own cache. Because:
    //  1) Sometimes the thumbnail api request could take too long so
    //     the extension may time out waiting for our response. But
    //     soon it may request the thumbnail again. In such case the
    //     cache would greatly speed it up.
    //  2) We have to save the thumbnail returned by the api to a
    //     local file anyway.

    if (FileTimeComparator(finfo).isOlderThan(kThumbCacheValidSecs)) {
        return false;
    }

    updateFileTimestamp(cached_file);

    *file = cached_file;
    return true;
}

void ThumbnailService::start()
{
    // We need to return thumbnail file path to the extension, so use absolute path.
    thumbnails_dir_ = QDir(seadriveInternalDir()).absoluteFilePath("thumbs");
    checkdir_with_mkdir(toCStr(thumbnails_dir_));
    cache_clean_timer_->start(kThumbCacheCleanIntervalSecs * 1000);
}

bool ThumbnailService::getThumbnail(const Account &account,
                                    const QString &repo_id,
                                    const QString &path,
                                    int size,
                                    int timeout_msecs,
                                    QString *file)
{
    if (!account.isValid()) {
        return false;
    }

    if (!canGenThumbnail(account, path)) {
        return false;
    }

    if (getThumbnailFromCache(repo_id, path, size, file)) {
        // Cache hit
        return true;
    }

    // file+size
    ThumbnailRequest request = newRequest(account, repo_id, path, size);

    ThumbnailWaiter waiter;
    {
        QMutexLocker lock(&waiters_mutex_);
        waiters_[request.id] = &waiter;
    }

    enqueueRequest(request);

    return waitForRequest(request, &waiter, timeout_msecs, file);
}

bool ThumbnailService::enqueueRequest(const ThumbnailRequest& request)
{
    {
        QMutexLocker lock(&queue_mutex_);
        queue_.enqueue(request);
    }
    QMetaObject::invokeMethod(this, "doSchedule", Qt::QueuedConnection);
    return true;
}

bool ThumbnailService::waitForRequest(const ThumbnailRequest& request,
                                      ThumbnailWaiter *waiter,
                                      int timeout_msecs,
                                      QString *file)
{
    bool ret = waiter->sem.tryAcquire(1, timeout_msecs);
    bool success = false;
    {
        QMutexLocker lock(&waiters_mutex_);
        waiters_.remove(request.id);
        success = ret && waiter->success;
    }
    if (success) {
        *file = request.cache_path;
    }
    return success;
}

// All requests are kick-started here in the main thread (via queued
// invocation). This way the downloader is only accessed from the
// main thread to avoid using any locks for it.
void ThumbnailService::doSchedule()
{
    if (!downloader_->hasFreeSlot()) {
        return;
    }
    ThumbnailRequest request;
    {
        QMutexLocker lock(&queue_mutex_);
        if (queue_.isEmpty()) {
            return;
        }
        request = queue_.dequeue();
    }
    downloader_->download(request);
}

class ThumbCacheCleaner : public QRunnable {
public:
    ThumbCacheCleaner(const QString& cache_dir) : cache_dir_(cache_dir) {};

    void run() {
        QDirIterator iterator(cache_dir_);
        QStringList files_to_delete;
        while (iterator.hasNext()) {
            iterator.next();
            QString file_path = iterator.filePath();
            QFileInfo finfo(file_path);
            if (!finfo.isFile()) {
                continue;
            }
            if (FileTimeComparator(finfo).isOlderThan(kThumbCacheValidSecs)) {
                files_to_delete.push_back(file_path);
            }
        }
        if (!files_to_delete.isEmpty()) {
            qDebug("[ThumbCacheCleaner] removing %d expired thumb cache", files_to_delete.size());
        }
        foreach (const QString& file_path, files_to_delete) {
            QFile(file_path).remove();
        }
    }
private:
    const QString cache_dir_;
};

void ThumbnailService::doCleanCache()
{
    ThumbCacheCleaner *cleaner = new ThumbCacheCleaner(thumbnails_dir_);
    QThreadPool::globalInstance()->start(cleaner);
}

void ThumbnailService::onRequestFinished(const ThumbnailRequest &request, bool success)
{
    {
        QMutexLocker lock(&waiters_mutex_);
        ThumbnailWaiter *waiter = waiters_.take(request.id);
        if (waiter) {
            waiter->success = success;
            waiter->sem.release();
        }
    }
    QMetaObject::invokeMethod(this, "doSchedule", Qt::QueuedConnection);
}

ThumbnailDownloader::ThumbnailDownloader(int max_slots)
    : max_slots_(max_slots)
{
}

bool ThumbnailDownloader::hasFreeSlot() const
{
    return !api_request_;
}

void ThumbnailDownloader::download(const ThumbnailRequest& request)
{
    current_request_ = request;
    const Account& account = request.account;
    if (!account.isValid()) {
        emit requestFinished(current_request_, false);
        return;
    }
    api_request_.reset(new GetThumbnailRequest(request.account,
                                               request.repo_id,
                                               request.path,
                                               request.size));
    connect(api_request_.data(), SIGNAL(success(const QPixmap&)),
            this, SLOT(onGetThumbnailSuccess(const QPixmap&)));
    connect(api_request_.data(), SIGNAL(failed(const ApiError&)),
            this, SLOT(onGetThumbnailFailed(const ApiError&)));

    api_request_->send();
}


void ThumbnailDownloader::onGetThumbnailSuccess(const QPixmap &thumbnail)
{
    api_request_.reset(nullptr);
    if (thumbnail.save(current_request_.cache_path)) {
        emit requestFinished(current_request_, true);
    } else {
        // Failed to save the thumb to local file
        emit requestFinished(current_request_, false);
    }
}

void ThumbnailDownloader::onGetThumbnailFailed(const ApiError &error)
{
    api_request_.reset(nullptr);
    emit requestFinished(current_request_, false);
}
