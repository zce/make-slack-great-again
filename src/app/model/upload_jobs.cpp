#include "app/model/upload_jobs.h"

#include "app/model/jobs.h"
#include "base/file.h"
#include "base/i18n.h"
#include "base/str.h"

#include <algorithm>
#include <utility>

namespace model {

namespace {

constexpr std::string_view kPrefix = "upload:";

} // namespace

UploadJobs::~UploadJobs() {
    for (const Upload &u : _uploads)
        jobs().end(u.footer);
}

UploadJobs::Id UploadJobs::begin(ConvRef conv, const std::vector<std::string> &paths) {
    Upload u;
    u.id   = _next++;
    u.conv = conv;
    u.name = paths.size() == 1 ? std::string(file::baseName(paths[0]))
                               : i18n::trn("%n file", "%n files", int64_t(paths.size()));
    u.footer = jobs().begin(i18n::arg(i18n::tr("Uploading %1"), u.name));
    _uploads.push_back(std::move(u));
    return _next - 1;
}

std::string UploadJobs::key(Id id) {
    return str::concat({kPrefix, str::number(int64_t(id))});
}

UploadJobs::Id UploadJobs::idOfKey(std::string_view key) const {
    if (!str::startsWith(key, kPrefix))
        return 0;
    uint64_t n = 0;
    for (char c : key.substr(kPrefix.size())) {
        if (c < '0' || c > '9')
            return 0;
        n = n * 10 + uint64_t(c - '0');
    }
    return n;
}

UploadJobs::Upload *UploadJobs::find(Id id) {
    const auto it = std::find_if(_uploads.begin(), _uploads.end(), [id](const Upload &u) {
        return u.id == id;
    });
    return it == _uploads.end() ? nullptr : &*it;
}

bool UploadJobs::running(Id id) const {
    return std::any_of(_uploads.begin(), _uploads.end(), [id](const Upload &u) {
        return u.id == id;
    });
}

void UploadJobs::progress(Id id, int64_t sent, int64_t total) {
    Upload *u = find(id);
    if (!u || total <= 0)
        return;
    sent = std::clamp<int64_t>(sent, 0, total);
    const std::string ratio = i18n::arg(
        i18n::tr("%1 of %2"),
        str::byteSize(sent, str::ByteSize::Exact),
        str::byteSize(total, str::ByteSize::Exact)
    );
    jobs().update(
        u->footer, str::concat({i18n::arg(i18n::tr("Uploading %1"), u->name), " \xC2\xB7 ", ratio})
    );
}

void UploadJobs::done(Id id) {
    end(id);
}

void UploadJobs::failed(Id id, std::string) {
    end(id);
}

void UploadJobs::stopped(Id id) {
    end(id);
}

void UploadJobs::end(Id id) {
    const auto it = std::find_if(_uploads.begin(), _uploads.end(), [id](const Upload &u) {
        return u.id == id;
    });
    if (it == _uploads.end())
        return;
    jobs().end(it->footer);
    _uploads.erase(it);
}

} // namespace model
