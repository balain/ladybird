/*
 * Copyright (c) 2026, Tim Flynn <trflynn89@ladybird.org>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <AK/Optional.h>
#include <AK/String.h>
#include <AK/Time.h>
#include <AK/Variant.h>
#include <AK/Vector.h>
#include <LibURL/URL.h>

namespace Ladybird {

struct BookmarkItem {
    struct Bookmark {
        URL::URL url;
        Optional<String> title;
        Optional<String> favicon_hash;
        bool favicon_is_site_fallback { false };
    };

    struct Folder {
        Optional<String> title;
        Vector<BookmarkItem> children;
    };

    String id;
    UnixDateTime date_added;
    UnixDateTime last_modified;
    Variant<Bookmark, Folder> data;

    bool is_bookmark() const { return data.has<Bookmark>(); }
    bool is_folder() const { return data.has<Folder>(); }

    Bookmark const& bookmark() const { return data.get<Bookmark>(); }
    Bookmark& bookmark() { return data.get<Bookmark>(); }

    Folder const& folder() const { return data.get<Folder>(); }
    Folder& folder() { return data.get<Folder>(); }
};

}
