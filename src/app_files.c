// The reader's links and attachments (app.rs's pick_link, pick_attachment, extract and copy): o
// lists the links to open or copy, A and w the attachments to open or save.
//
// Not as the Rust (ORD-362): copying is ix/platform's clipboard alone, with no OSC 52 for a
// terminal over SSH (escape codes are ix/tui's), and the clipboard on Linux isn't there yet.
#include "app.h"

#include "decl.h"
#include "platform.h"
#include "tmail.h"

void tmail_app_pick_link(struct tmail_app *app) {
    const struct tmail_app_reader *r = app->reader;
    if (r == nullptr || !r->has_body) {
        return;
    }
    const struct tmail_bufs *links = &r->body.links;
    if (links->len == 0) {
        tmail_app_info(app, STR("No links in this message"));
        return;
    }
    struct allocator *a = app->a;
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_links;
    buf_init(&p->folder, a);
    buf_init(&p->title, a);
    buf_put(&p->title, STR(" Open a link "));
    struct buf line;
    buf_init(&line, a);
    for (size_t n = 0; n < links->len; n++) {
        str link = buf_str(&links->items[n]);
        buf_clear(&line);
        tmail_one_line(link, 300, &line);
        tmail_bufs_push(&p->items, buf_str(&line), a);
        buf_clear(&line);
        tmail_link_host(link, &line);
        tmail_bufs_push(&p->hosts, buf_str(&line), a);
        buf_clear(&line);
        tmail_body_link_text(&r->body, n, &line);
        tmail_bufs_push(&p->saids, buf_str(&line), a);
    }
    buf_drop(&line);
    tmail_app_picker_close(app);
    app->picker = p;
}

void tmail_app_pick_attachment(struct tmail_app *app) {
    const struct tmail_app_reader *r = app->reader;
    if (r == nullptr || !r->has_parsed) {
        return;
    }
    const struct tmail_attachments *files = &r->parsed.attachments;
    if (files->len == 0) {
        tmail_app_info(app, STR("No attachments in this message"));
        return;
    }
    struct allocator *a = app->a;
    struct tmail_picker *p = ALLOC_ZEROED(a, struct tmail_picker, 1);
    p->kind = tmail_picker_attachments;
    buf_init(&p->folder, a);
    buf_init(&p->title, a);
    buf_put(&p->title, STR(" Attachments "));
    struct buf line;
    struct buf size;
    buf_init(&line, a);
    buf_init(&size, a);
    for (size_t n = 0; n < files->len; n++) {
        const struct tmail_attachment *f = &files->items[n];
        buf_clear(&line);
        buf_clear(&size);
        tmail_size_said(f->size, &size);
        buf_format(&line, "%.*s  (%.*s, %.*s)", (int)f->name.len, f->name.ptr, (int)f->mime.len, f->mime.ptr,
                   (int)size.len, size.ptr);
        tmail_bufs_push(&p->items, buf_str(&line), a);
    }
    buf_drop(&size);
    buf_drop(&line);
    tmail_app_picker_close(app);
    app->picker = p;
}

void tmail_app_copy(struct tmail_app *app, str text) {
    struct error e;
    if (platform_clipboard_set_text(text, &e) == status_ok) {
        tmail_app_info(app, STR("Copied"));
    } else {
        tmail_app_error(app, STR("Couldn't copy it"));
    }
}

void tmail_app_picked(struct tmail_app *app, const struct tmail_picker *p, struct tui_key_event key) {
    const struct tmail_app_reader *r = app->reader;
    size_t n = p->selected;
    bool y = key.code.key == tui_key_char && key.code.ch == 'y';
    bool s = key.code.key == tui_key_char && key.code.ch == 's';
    bool enter = key.code.key == tui_key_enter;
    if (r == nullptr) {
        return;
    }
    if (p->kind == tmail_picker_links) {
        if (!r->has_body || n >= r->body.links.len) {
            return;
        }
        // Copied before anything changes the reader.
        struct buf link;
        buf_init(&link, app->a);
        buf_put(&link, buf_str(&r->body.links.items[n]));
        if (y) {
            tmail_app_copy(app, buf_str(&link));
        } else {
            tmail_app_open_link(app, buf_str(&link));
        }
        buf_drop(&link);
        return;
    }
    if (!r->has_parsed || n >= r->parsed.attachments.len) {
        return;
    }
    const struct tmail_attachment *f = &r->parsed.attachments.items[n];
    uint32_t index = f->index;
    str name = buf_str(&f->name);
    if (s) {
        tmail_app_extract(app, index, name, false, false);
    } else if (enter && tmail_safe_to_open(name)) {
        tmail_app_extract(app, index, name, true, false);
    } else if (enter) {
        struct tmail_confirm q = {.kind = tmail_confirm_open_attachment, .index = index};
        buf_init(&q.folder, app->a);
        buf_init(&q.name, app->a);
        buf_put(&q.name, name);
        tmail_app_ask(app, &q);
    }
}

// --- Saving, on a job ---------------------------------------------------------------------------------

struct files_job {
    struct platform_queue *q;
    uint64_t job;
    struct buf raw;
    uint32_t index;
    struct buf listed;
    struct buf dir;
    bool open;
    bool confirmed;
};

static void files_job_free(struct files_job *j) {
    platform_queue_unref(j->q);
    buf_drop(&j->raw);
    buf_drop(&j->listed);
    buf_drop(&j->dir);
    ALLOC_DROP(alloc_heap(), j, 1);
}

static void files_run(void *arg) {
    struct files_job *j = arg;
    struct allocator *a = alloc_heap();
    struct tmail_app_event *e = ALLOC_ZEROED(a, struct tmail_app_event, 1);
    tmail_app_event_init(e, tmail_app_extracted);
    e->job = j->job;
    e->open = j->open;
    e->confirmed = j->confirmed;
    struct buf name;
    struct buf bytes;
    buf_init(&name, a);
    buf_init(&bytes, a);
    if (!tmail_attachment(buf_str(&j->raw), j->index, &name, &bytes)) {
        buf_put(&e->error, STR("That attachment can't be read"));
    } else if (!str_eq(buf_str(&name), buf_str(&j->listed))) {
        // The message under the reader may have been fetched again since its files were listed: the
        // file is the one shown, or nothing.
        buf_put(&e->error, STR("The message changed since its files were listed: open it again"));
    } else {
        struct error err;
        e->ok = tmail_save_new(buf_str(&j->dir), buf_str(&name), buf_str(&bytes), &e->raw, &err) == status_ok;
        if (!e->ok) {
            buf_put(&e->error, error_text(&err));
        }
    }
    buf_drop(&bytes);
    buf_drop(&name);
    struct platform_queue *q = platform_queue_ref(j->q);
    files_job_free(j);
    tmail_app_post(q, e);
    platform_queue_unref(q);
}

void tmail_app_extract(struct tmail_app *app, uint32_t index, str listed, bool open, bool confirmed) {
    const struct tmail_app_reader *r = app->reader;
    if (r == nullptr || !r->has_raw) {
        return;
    }
    if (app->demo) {
        tmail_app_info(app, STR("The demo's files are made up: nothing is saved"));
        return;
    }
    struct allocator *a = alloc_heap();
    struct buf dir;
    buf_init(&dir, a);
    bool has_dir = false;
    if (open) {
        if (app->has_data_dir) {
            platform_path_join(&dir, buf_str(&app->data_dir), STR("opened"));
            has_dir = true;
        }
    } else {
        has_dir = tmail_settings_downloads(&app->settings, &dir);
    }
    if (!has_dir) {
        buf_drop(&dir);
        tmail_app_error(app, STR("No folder to save in"));
        return;
    }
    struct files_job *j = ALLOC_ZEROED(a, struct files_job, 1);
    j->q = platform_queue_ref(app->events);
    j->job = tmail_app_job_id(app);
    buf_init(&j->raw, a);
    buf_put(&j->raw, buf_str(&r->raw));
    j->index = index;
    buf_init(&j->listed, a);
    buf_put(&j->listed, listed);
    j->dir = dir;
    j->open = open;
    j->confirmed = confirmed;
    if (!tmail_app_job_start(app, j->job, files_run, j)) {
        files_job_free(j);
        tmail_app_error(app, STR("That attachment can't be read"));
    }
}

void tmail_app_on_extracted(struct tmail_app *app, const struct tmail_app_event *e) {
    if (!e->ok) {
        tmail_app_error(app, buf_str(&e->error));
        return;
    }
    str path = buf_str(&e->raw);
    struct buf shown;
    buf_init(&shown, app->a);
    tmail_shown(path, &shown);
    if (e->open && !e->confirmed && !tmail_safe_to_open(platform_path_file_name(path))) {
        // What's opened without a yes is checked again, by the name it was saved under.
        tmail_app_errorf(app, "Not opened: %.*s is a kind of file that asks first", (int)shown.len, shown.ptr);
    } else if (e->open) {
        struct error err;
        if (platform_open_outside(path, STR(""), STR(""), &err) != status_ok) {
            str why = error_text(&err);
            tmail_app_errorf(app, "Couldn't open it: %.*s", (int)why.len, why.ptr);
        }
    } else {
        tmail_app_infof(app, "Saved %.*s", (int)shown.len, shown.ptr);
    }
    buf_drop(&shown);
}
