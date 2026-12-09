// HTML laid out as text: the Rust's html2text's output for the same HTML (rich() and plain(), no
// table borders), taken from html2text 0.17.1 itself.
#include "../src/tmail.h"

#include "check.h"

static bool plain_is(const char *html, size_t width, const char *want) {
    struct buf out;
    buf_init(&out, alloc_heap());
    tmail_html_plain(str_from(html), width, &out);
    bool same = str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "plain: got\n%.*s---\nwant\n%s---\n", (int)out.len, out.ptr, want);
    }
    buf_drop(&out);
    return same;
}

// Each line's pieces as [text|mark,mark] (innermost mark first), a line a row.
static void rich_dump(const struct tmail_html_text *t, struct buf *out) {
    static const char *const names[] = {"Link", "Image", "Strong", "Emphasis", "Code", "Preformat", "Strikeout"};
    for (size_t i = 0; i < t->lines.len; i++) {
        const struct tmail_html_line *l = &t->lines.items[i];
        for (size_t k = 0; k < l->len; k++) {
            buf_put_byte(out, '[');
            buf_put(out, buf_str(&l->items[k].text));
            buf_put_byte(out, '|');
            for (size_t tag = l->items[k].tag; tag != TMAIL_HTML_NONE; tag = t->tags.items[tag].parent) {
                buf_put(out, str_from(names[t->tags.items[tag].mark]));
                if (t->tags.items[tag].mark == tmail_html_mark_link) {
                    buf_put_byte(out, '=');
                    buf_put(out, buf_str(&t->urls.items[t->tags.items[tag].url]));
                }
                buf_put_byte(out, ',');
            }
            buf_put_byte(out, ']');
        }
        buf_put_byte(out, '\n');
    }
}

static bool rich_is(const char *html, size_t width, const char *want) {
    struct tmail_html_text t;
    tmail_html_rich(str_from(html), width, &t, alloc_heap());
    struct buf out;
    buf_init(&out, alloc_heap());
    rich_dump(&t, &out);
    bool same = str_eq(buf_str(&out), str_from(want));
    if (!same) {
        fprintf(stderr, "rich: got\n%.*s---\nwant\n%s---\n", (int)out.len, out.ptr, want);
    }
    buf_drop(&out);
    tmail_html_text_drop(&t);
    return same;
}

int main(void) {
    CHECK(plain_is("<p>Hello <b>there</b> <a href=\"https://x/\">click</a></p><p>Bye</p>", 76,
                   "Hello **there** [click][1]\n\nBye\n\n[1]: https://x/\n"));
    CHECK(plain_is("<ul><li>a</li><li>b</li></ul><ol start=\"9\"><li>a</li><li>b</li></ol>", 76,
                   "* a\n* b\n9.  a\n10. b\n"));
    CHECK(plain_is("<p>x</p><blockquote>q <i>i</i> <em>e</em></blockquote><h1>Sale</h1><h3>Small</h3>y", 76,
                   "x\n\n> q i *e*\n\n# Sale\n\n### Small\n\ny\n"));
    CHECK(plain_is("a&amp;b &lt;&nbsp;&eacute;&#233;&#x41;&copy &notit; &hellip;", 76,
                   "a&b <\xc2\xa0\xc3\xa9\xc3\xa9" "A\xc2\xa9 \xc2\xacit; \xe2\x80\xa6\n"));
    CHECK(plain_is("a<br>b<br><br>c<div>d</div>e<pre>  x  y\nz</pre>f", 76, "a\nb\n\nc\nd\ne\n\n  x  y\nz\n\nf\n"));
    CHECK(plain_is("<table><tr><td>a</td><td>bb</td></tr><tr><td>longer cell</td><td>x</td></tr></table>after", 76,
                   "a           bb\nlonger cell x \nafter\n"));
    CHECK(plain_is("<p>aaa bbb ccc dddddddddd</p>", 7, "aaa bbb\nccc\nddddddd\nddd\n"));
    CHECK(plain_is("<script>x</script><style>p{}</style>y<img src=\"a.png\" alt=\"logo\"><img src=\"b\"> <code>c</code> "
                   "<s>st</s> <dl><dt>T</dt><dd>D</dd></dl>",
                   76, "y[logo] `c` s\xcc\xb6t\xcc\xb6\n\n*T*\n  D\n"));
    CHECK(rich_is("<html><body><h1>Sale</h1><p>Hello <b>there</b>, <a href=\"https://shop.example/x\">click</a>"
                  "<img src=\"https://tracker.example/p.gif\" alt=\"logo\"></p><p></p><p></p><p></p><p>Bye</p></body></html>",
                  60,
                  "[# Sale|]\n\n[Hello |][there|Strong,][, |][click|Link=https://shop.example/x,][logo|Image,]\n\n[Bye|]\n"));
    CHECK(rich_is("<table><tr><td>Name</td><td>A long cell with words in it</td></tr></table><pre>a\tb</pre>", 30,
                  "[Nam A long cell with words in |]\n[e   it                        |]\n\n[a       b|Preformat,]\n"));
    // The deepest nesting a sender can write, behind a hundred quotes, is laid out
    // whatever stack the caller has (mail.rs's the_deepest_html_allowed_is_laid_out_on_the_render_stack).
    {
        struct buf deep;
        buf_init(&deep, alloc_heap());
        for (size_t i = 0; i < 100; i++) {
            buf_put(&deep, STR("<blockquote>"));
        }
        for (size_t i = 0; i < 5000; i++) {
            buf_put(&deep, STR("<div><span>"));
        }
        buf_put(&deep, STR("deepest"));
        struct buf out;
        buf_init(&out, alloc_heap());
        tmail_html_plain(buf_str(&deep), 400, &out);
        CHECK(str_find(buf_str(&out), STR("deepest")) < out.len);
        struct tmail_html_text t;
        tmail_html_rich(buf_str(&deep), 20, &t, alloc_heap());
        CHECK(t.lines.len > 0);
        tmail_html_text_drop(&t);
        buf_drop(&out);
        buf_drop(&deep);
    }
    return check_end("html_test");
}
