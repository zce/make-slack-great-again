// A send with files, as the user sees it go up: a background job in the
// footer's task list (model::jobs()) while it runs, with byte progress in its
// line. The backends that upload own one and tell it how each send goes.
#pragma once

#include "app/model/store.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace model {

class UploadJobs {
public:
    using Id = uint64_t;

    UploadJobs() = default;
    ~UploadJobs(); // the footer's jobs end
    UploadJobs(const UploadJobs &)            = delete;
    UploadJobs &operator=(const UploadJobs &) = delete;

    // Local `paths` start going up into `conv`: named after the file, or
    // "3 files".
    Id                 begin(ConvRef conv, const std::vector<std::string> &paths);
    // `sent` of all its files' `total` bytes are up.
    void               progress(Id id, int64_t sent, int64_t total);
    // It ended: shared, refused (`why`) or taken back (undo, Stop). Unknown
    // or already ended ids are ignored.
    void               done(Id id);
    void               failed(Id id, std::string why);
    void               stopped(Id id);
    bool               running(Id id) const;
    // Its stable id ("upload:<n>").
    static std::string key(Id id);
    Id                 idOfKey(std::string_view key) const;

private:
    struct Upload {
        Id          id     = 0;
        ConvRef     conv   = kNoConv;
        int         footer = 0; // model::jobs()'s id while it runs
        std::string name;       // the file, or "3 files"
    };
    Upload *find(Id id);
    void    end(Id id);

    std::vector<Upload> _uploads;
    Id                  _next = 1;
};

} // namespace model
