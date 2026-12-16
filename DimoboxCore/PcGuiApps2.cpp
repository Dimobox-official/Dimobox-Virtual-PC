#include "PcGui.h"
#include "PcGuiFont.h"
#include "PcGuiText.h"
#include "PcHttp.h"
#include "Lang.h"
#include "PcMedia.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <random>
#include <mutex>
#include <thread>


// Программы оболочки Dimobox Core, часть 2: браузер, рисование, часы, змейка, звук через Intel HD Audio.

namespace
{
    const uint32_t Face = 0xF0F2F5;
    const uint32_t Black = 0x1C2430;
    const uint32_t White = 0xFFFFFF;
    const uint32_t Navy = 0x2F6FD0;
    const uint32_t Link = 0x1A5FC8;

    // те же номера, что и в PcGuiApps.cpp
    const int CmdBrowser = 3800;
    const int CmdPaint = 3900;
    const int CmdSnakeNew = 3950;

    enum { BrBack = 0, BrHome, BrReload, BrGo, BrAddress, BrUp, BrDown, BrWallpaper };

    uint64_t NowMs()
    {
        using namespace std::chrono;

        return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    void PutUtf8(std::string& out, uint32_t c)
    {
        if (c < 0x80) out += (char)c;
        else if (c < 0x800) { out += (char)(0xC0 | (c >> 6)); out += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { out += (char)(0xE0 | (c >> 12)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
        else { out += (char)(0xF0 | (c >> 18)); out += (char)(0x80 | ((c >> 12) & 0x3F)); out += (char)(0x80 | ((c >> 6) & 0x3F)); out += (char)(0x80 | (c & 0x3F)); }
    }

    std::string Lower(std::string s)
    {
        for (char& c : s)
        {
            c = (char)std::tolower((unsigned char)c);
        }

        return s;
    }

    // windows-1251 -> UTF-8 (русские сайты без UTF-8)
    std::string FromCp1251(const std::string& s)
    {
        std::string out;

        for (unsigned char c : s)
        {
            if (c < 0x80) out += (char)c;
            else if (c >= 0xC0) PutUtf8(out, 0x410 + (c - 0xC0));
            else if (c == 0xA8) PutUtf8(out, 0x401);
            else if (c == 0xB8) PutUtf8(out, 0x451);
            else if (c == 0xAB) PutUtf8(out, 0xAB);
            else if (c == 0xBB) PutUtf8(out, 0xBB);
            else if (c == 0x96 || c == 0x97) out += '-';
            else if (c == 0xA0) out += ' ';
            else if (c == 0xB9) PutUtf8(out, 0x2116);
            else out += '?';
        }

        return out;
    }

    // &amp; &#1234; &#x4F; ...
    uint32_t Entity(const std::string& name)
    {
        if (name.empty())
        {
            return 0;
        }

        if (name[0] == '#')
        {
            return name.size() > 1 && (name[1] == 'x' || name[1] == 'X') ? (uint32_t)std::strtoul(name.c_str() + 2, nullptr, 16) :
                (uint32_t)std::strtoul(name.c_str() + 1, nullptr, 10);
        }

        static const struct { const char* n; uint32_t c; } table[] =
        {
            { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' }, { "nbsp", ' ' },
            { "copy", 0xA9 }, { "reg", 0xAE }, { "laquo", 0xAB }, { "raquo", 0xBB }, { "mdash", 0x2014 }, { "ndash", 0x2013 },
            { "hellip", 0x2026 }, { "middot", 0xB7 }, { "bull", 0x2022 }, { "rsquo", 0x2019 }, { "lsquo", 0x2018 },
            { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "deg", 0xB0 }, { "times", 'x' }, { "euro", 0x20AC }, { "trade", 0x2122 },
        };

        for (const auto& t : table)
        {
            if (name == t.n)
            {
                return t.c;
            }
        }

        return 0;
    }

    // &amp; и т. п. в значениях атрибутов -> UTF-8
    std::string Decode(const std::string& s)
    {
        std::string out;

        for (size_t i = 0; i < s.size(); i++)
        {
            size_t semi = s[i] == '&' ? s.find(';', i) : std::string::npos;
            uint32_t code = semi != std::string::npos && semi - i < 10 ? Entity(s.substr(i + 1, semi - i - 1)) : 0;

            if (code)
            {
                PutUtf8(out, code);
                i = semi;
            }
            else
            {
                out += s[i];
            }
        }

        return out;
    }

    std::string Encode(const std::string& s)
    {
        static const char* hex = "0123456789ABCDEF";
        std::string out;

        for (unsigned char c : s)
        {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char)c;
            else if (c == ' ') out += '+';
            else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
        }

        return out;
    }

    // Конец тега ищется вне кавычек, иначе '>' внутри атрибута ломает разметку.
    size_t TagEnd(const std::string& html, size_t start)
    {
        char quote = 0;
        for (size_t i = start; i < html.size(); ++i)
        {
            const char c = html[i];
            if (quote)
            {
                if (c == quote) quote = 0;
            }
            else if (c == '"' || c == '\'') quote = c;
            else if (c == '>') return i;
        }
        return std::string::npos;
    }

    std::string HtmlAttribute(const std::string& tag, size_t position, const char* key)
    {
        if (position == std::string::npos) return {};
        while (position < tag.size())
        {
            while (position < tag.size() && (std::isspace((unsigned char)tag[position]) || tag[position] == '/')) ++position;
            const size_t begin = position;
            while (position < tag.size() && !std::isspace((unsigned char)tag[position]) &&
                tag[position] != '=' && tag[position] != '/') ++position;
            if (position == begin) break;
            const std::string name = Lower(tag.substr(begin, position - begin));
            while (position < tag.size() && std::isspace((unsigned char)tag[position])) ++position;
            if (position >= tag.size() || tag[position] != '=') continue;
            ++position;
            while (position < tag.size() && std::isspace((unsigned char)tag[position])) ++position;
            if (position == tag.size()) break;
            const char quote = tag[position] == '"' || tag[position] == '\'' ? tag[position++] : 0;
            const size_t value = position;
            while (position < tag.size() && (quote ? tag[position] != quote : !std::isspace((unsigned char)tag[position]))) ++position;
            if (name == key) return tag.substr(value, position - value);
            if (quote && position < tag.size()) ++position;
        }
        return {};
    }

    // ссылка относительно адреса страницы
    std::string Resolve(const std::string& base, std::string href)
    {
        while (!href.empty() && (href.back() == ' ' || href.back() == '\n' || href.back() == '\r'))
        {
            href.pop_back();
        }

        if (href.empty() || href[0] == '#' || Lower(href).rfind("javascript:", 0) == 0 || Lower(href).rfind("mailto:", 0) == 0)
        {
            return {};
        }

        if (href.find("://") != std::string::npos)
        {
            return href;
        }

        size_t scheme = base.find("://");

        if (scheme == std::string::npos)
        {
            return href;
        }

        if (href.rfind("//", 0) == 0)
        {
            return base.substr(0, scheme + 1) + href;
        }

        const size_t hostEnd = base.find_first_of("/?#", scheme + 3);
        std::string origin = hostEnd == std::string::npos ? base : base.substr(0, hostEnd);

        if (href[0] == '/')
        {
            return origin + href;
        }

        const std::string clean = base.substr(0, base.find_first_of("?#"));
        const std::string dir = clean.size() == origin.size() ? origin + "/" : clean.substr(0, clean.find_last_of('/') + 1);

        if (href[0] == '?')
        {
            return clean + href;
        }

        // ./ и ../
        std::string path = dir + href;
        size_t at;

        while ((at = path.find("/./")) != std::string::npos)
        {
            path.erase(at, 2);
        }

        while ((at = path.find("/../")) != std::string::npos && at > origin.size())
        {
            size_t prev = path.rfind('/', at - 1);
            path.erase(prev, at + 3 - prev);
        }

        return path;
    }

    const char* HomePage =
        "<html><head><title>Dimobox Browser</title></head><body>"
        "<h1>Dimobox Browser</h1>"
        "<p>A small web browser of Dimobox Core. Type an address or words to search in the field above and press Enter.</p>"
        "<h2>Start</h2><ul>"
        "<li><a href=\"https://lite.duckduckgo.com/lite/\">DuckDuckGo Lite</a> - search</li>"
        "<li><a href=\"http://frogfind.com/\">FrogFind</a> - search for small browsers (works without HTTPS)</li>"
        "<li><a href=\"https://ru.m.wikipedia.org/\">Wikipedia (ru)</a> and <a href=\"https://en.m.wikipedia.org/\">Wikipedia (en)</a></li>"
        "<li><a href=\"http://info.cern.ch/hypertext/WWW/TheProject.html\">The first web site (CERN, 1991)</a></li>"
        "<li><a href=\"http://68k.news/\">68k.news</a> - news for old computers</li>"
        "<li><a href=\"https://text.npr.org/\">text.npr.org</a></li>"
        "<li><a href=\"https://example.com/\">example.com</a></li>"
        "</ul>"
        "<h2>Keys</h2><p>Up/Down, PgUp/PgDn: scroll. Backspace: back. F5: reload. Tab: address field.</p>"
        "<p>Pages show text, links and supported images. JavaScript and CSS are not run.</p>"
        "</body></html>";
}


struct PcCoreGui::WebJob
{
    std::atomic<bool> done{ false };
    PcHttpResult result;
};


// картинки страницы: загружаются по очереди в отдельном потоке, уменьшаются до 480 точек по ширине
struct PcCoreGui::WebImageJob
{
    std::mutex lock;
    std::vector<std::pair<int, WebImage>> ready;
    std::atomic<bool> stop{ false };
};


std::string PcCoreGui::BrowserText() const
{
    std::string out;

    for (const WebLine& line : webLines)
    {
        int end = -1;
        for (const WebWord& w : line.words)
        {
            if (end >= 0 && w.x > end) out += ' ';
            out += w.text;
            end = w.x + w.width;
        }

        out += "\n";
    }

    return out;
}


void PcCoreGui::BrowserOpen(const std::string& source, bool remember)
{
    std::string url = source;

    while (!url.empty() && url.back() == ' ')
    {
        url.pop_back();
    }

    while (!url.empty() && url[0] == ' ')
    {
        url.erase(0, 1);
    }

    if (url.empty())
    {
        return;
    }

    // слова без точки — поиск
    if (url != "about:home" && url.find("://") == std::string::npos &&
        (url.find(' ') != std::string::npos || url.find('.') == std::string::npos))
    {
        url = "http://frogfind.com/?q=" + Encode(url);
    }

    if (remember && !browserUrl.empty() && browserUrl != url &&
        (browserHistory.empty() || browserHistory.back() != browserUrl))
    {
        browserHistory.push_back(browserUrl);

        if (browserHistory.size() > 50)
        {
            browserHistory.erase(browserHistory.begin());
        }
    }

    browserUrl = url;
    browserEditing = false;
    dirty = true;

    if (url == "about:home")
    {
        webJob.reset();
        BrowserSetPage(HomePage, url, "text/html");
        return;
    }

    webStatus = "Loading...";

    auto job = std::make_shared<WebJob>();

    webJob = job;

    std::thread([job, url]
        {
            PcHttpResult r = PcHttpGet(url);

#ifndef _WIN32
            // без HTTPS: страницу отдаёт упрощающий прокси FrogFind по http
            if (!r.ok && url.rfind("https://", 0) == 0)
            {
                r = PcHttpGet("http://frogfind.com/read.php?a=" + url);
            }
#endif

            job->result = std::move(r);
            job->done = true;
        }).detach();
}


void PcCoreGui::BrowserTick()
{
    BrowserImagesTick();

    if (!webJob || !webJob->done)
    {
        return;
    }

    std::shared_ptr<WebJob> job = std::move(webJob);
    PcHttpResult& r = job->result;

    if (!r.ok)
    {
        BrowserSetPage("<html><head><title>Error</title></head><body><h1>Cannot open the page</h1><p>" + browserUrl + "</p><p>" +
            r.error + "</p><p><a href=\"about:home\">Home</a></p></body></html>", browserUrl, "text/html");
        webStatus = r.error;
        return;
    }

    // <meta http-equiv="refresh" content="0;URL=...">: перенаправление страницей (так ведут ссылки результатов
    // DuckDuckGo Lite: duckduckgo.com/l/?uddg=...). Без записи в историю, не больше 5 подряд
    {
        std::string head = Lower(r.body.substr(0, std::min<size_t>(r.body.size(), 8192)));
        size_t meta = head.find("http-equiv");
        size_t refresh = meta == std::string::npos ? std::string::npos : head.find("refresh", meta);
        size_t tagEnd = refresh == std::string::npos ? std::string::npos : head.find('>', refresh);
        size_t at = tagEnd == std::string::npos ? std::string::npos : head.find("url=", refresh);

        if (at != std::string::npos && at < tagEnd && webRefreshes < 5)
        {
            std::string target = r.body.substr(at + 4, tagEnd - at - 4);

            while (!target.empty() && (target[0] == '"' || target[0] == '\'' || target[0] == ' '))
            {
                target.erase(0, 1);
            }

            // до закрывающей кавычки или пробела
            target = target.substr(0, target.find_first_of("\"' "));

            target = Resolve(r.url.empty() ? browserUrl : r.url, Decode(target));

            if (!target.empty())
            {
                webRefreshes++;
                BrowserOpen(target, false);
                return;
            }
        }
    }

    webRefreshes = 0;

    BrowserSetPage(r.body, r.url.empty() ? browserUrl : r.url, r.contentType);

    webStatus = "HTTP " + std::to_string(r.status) + ", " + std::to_string(r.body.size() / 1024) + " KB";
}


// Поддерживаются формы GET без пароля.
void PcCoreGui::BrowserSubmit(int form, int button)
{
    if (form < 0 || form >= (int)webForms.size()) return;
    if (webForms[(size_t)form].method == "post")
    {
        webStatus = "POST form submission is not supported";
        dirty = true;
        return;
    }
    std::string action = webForms[(size_t)form].action;
    std::string query;

    for (size_t k = 0; k < webFields.size(); k++)
    {
        const WebField& f = webFields[k];

        if (f.form != form || f.name.empty() || (f.type == "submit" && (int)k != button))
        {
            continue;
        }

        if (f.type == "password")
        {
            webStatus = "Password fields cannot be sent as a URL";
            dirty = true;
            return;
        }
        query += (query.empty() ? "" : "&") + Encode(f.name) + "=" + Encode(f.value);
    }

    size_t hash = action.find('#');

    if (hash != std::string::npos)
    {
        action.erase(hash);
    }

    webFieldFocus = -1;
    BrowserOpen(action + (action.find('?') == std::string::npos ? "?" : "&") + query);
}


void PcCoreGui::BrowserImagesTick()
{
    if (!webImageJob)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(webImageJob->lock);

    for (auto& item : webImageJob->ready)
    {
        if (item.first < (int)webImages.size())
        {
            webImages[(size_t)item.first].px = std::move(item.second.px);
            webImages[(size_t)item.first].w = item.second.w;
            webImages[(size_t)item.first].h = item.second.h;
            webLayoutWidth = -1;
            dirty = true;
        }
    }

    webImageJob->ready.clear();
}


void PcCoreGui::BrowserSetPage(const std::string& source, const std::string& url, const std::string& contentType)
{
    browserUrl = url;
    webBlocks.clear();
    if (webImageJob)
    {
        webImageJob->stop = true;
        webImageJob.reset();
    }
    webImages.clear();
    webForms.clear();
    webFields.clear();
    webFieldFocus = -1;
    webLinks.clear();
    webTitle.clear();
    webScroll = 0;
    webLayoutWidth = -1;
    dirty = true;

    std::string body = source;
    std::string lowerType = Lower(contentType);

    // картинка: показать целиком (её можно сделать обоями рабочего стола)
    webImage.clear();
    webImageW = webImageH = 0;

    if (lowerType.rfind("image/", 0) == 0 || (!source.empty() && (unsigned char)source[0] == 0x89 && source.compare(1, 3, "PNG") == 0) ||
        (source.size() > 3 && (unsigned char)source[0] == 0xFF && (unsigned char)source[1] == 0xD8))
    {
        std::vector<uint8_t> bytes(source.begin(), source.end());

        if (PcMedia::DecodeImage(bytes, webImageW, webImageH, webImage))
        {
            webTitle = url.substr(url.find_last_of('/') + 1) + "  " + std::to_string(webImageW) + " x " + std::to_string(webImageH);
            return;
        }
    }
    std::string head = Lower(source.substr(0, std::min<size_t>(source.size(), 2048)));

    if (lowerType.find("1251") != std::string::npos || (lowerType.find("utf-8") == std::string::npos && head.find("windows-1251") != std::string::npos))
    {
        body = FromCp1251(source);
    }

    const bool plainText = lowerType.find("text/plain") != std::string::npos;
    const std::string lowerBody = plainText ? std::string() : Lower(body);
    std::string baseUrl = url;
    bool baseSeen = false;

    WebBlock block;
    int style = 0, bold = 0, heading = 0, link = -1, listDepth = 0, currentForm = -1;
    bool pre = plainText;
    bool spaceBefore = false, pendingSpace = false;
    std::string word;

    auto flushWord = [&]()
    {
        if (!word.empty())
        {
            int s = heading ? 3 : pre ? 2 : bold ? 1 : style;

            block.runs.push_back({ std::move(word), s, link, -1, -1, spaceBefore });
            word.clear();
        }
    };

    auto newBlock = [&](int gap)
    {
        flushWord();

        if (!block.runs.empty())
        {
            webBlocks.push_back(block);
        }

        block = WebBlock();
        pendingSpace = false;
        block.indent = std::min(8, listDepth) * 18;
        block.pre = pre;
        block.gapBefore = gap;
    };

    auto addChar = [&](uint32_t c)
    {
        if (pre && c == '\r') return;
        if (pre && c == '\n')
        {
            newBlock(0);
            return;
        }

        if (!pre && (c == ' ' || c == '\n' || c == '\r' || c == '\t'))
        {
            flushWord();
            pendingSpace = true;
            return;
        }

        if (word.empty())
        {
            spaceBefore = pendingSpace;
            pendingSpace = false;
        }

        if (c == '\t')
        {
            word += "    ";
            return;
        }

        PutUtf8(word, c);
    };

    size_t i = 0;
    size_t n = body.size();

    while (i < n)
    {
        char c = body[i];

        if (c == '<' && !plainText && i + 1 < n &&
            (std::isalpha((unsigned char)body[i + 1]) || body[i + 1] == '/' || body[i + 1] == '!' || body[i + 1] == '?'))
        {
            // комментарий
            if (body.compare(i, 4, "<!--") == 0)
            {
                size_t end = body.find("-->", i + 4);
                i = end == std::string::npos ? n : end + 3;
                continue;
            }

            size_t end = TagEnd(body, i + 1);

            if (end == std::string::npos)
            {
                break;
            }

            std::string tag = body.substr(i + 1, end - i - 1);
            i = end + 1;

            bool closing = !tag.empty() && tag[0] == '/';
            std::string rest = closing ? tag.substr(1) : tag;
            size_t nameEnd = rest.find_first_of(" \t\r\n/");
            std::string name = Lower(rest.substr(0, nameEnd));

            const auto attribute = [&](const char* key) { return HtmlAttribute(rest, nameEnd, key); };
            const auto closeAfter = [&](size_t closingPos)
            {
                const auto endOfTag = TagEnd(body, closingPos);
                return endOfTag == std::string::npos ? n : endOfTag + 1;
            };
            if (!closing && name == "base" && !baseSeen)
            {
                const auto href = Resolve(url, Decode(attribute("href")));
                if (href.starts_with("https://") || href.starts_with("http://"))
                {
                    baseUrl = href;
                    baseSeen = true;
                }
                continue;
            }

            // содержимое этих элементов не показывается
            if (!closing && (name == "script" || name == "style" || name == "noscript" || name == "svg" || name == "template"))
            {
                size_t stop = lowerBody.find("</" + name, i);
                i = stop == std::string::npos ? n : closeAfter(stop);
                continue;
            }

            if (!closing && name == "title")
            {
                size_t stop = lowerBody.find("</title", i);
                std::string t = body.substr(i, stop == std::string::npos ? 0 : stop - i);

                webTitle = Decode(t);
                i = stop == std::string::npos ? n : closeAfter(stop);
                continue;
            }

            if (name == "br")
            {
                newBlock(0);
            }
            else if (name == "p" || name == "div" || name == "tr" || name == "table" || name == "section" || name == "article" ||
                name == "header" || name == "footer" || name == "nav" || name == "blockquote" ||
                name == "dt" || name == "dd" || name == "main" || name == "aside" || name == "figure" || name == "center")
            {
                newBlock(name == "p" ? 6 : 0);
            }
            else if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6')
            {
                newBlock(10);
                heading = closing ? 0 : 1;
            }
            else if (name == "ul" || name == "ol")
            {
                listDepth = std::max(0, listDepth + (closing ? -1 : 1));
                newBlock(4);
            }
            else if (name == "li" && !closing)
            {
                newBlock(0);
                block.runs.push_back({ "•", 0, -1 });
                pendingSpace = true;
            }
            else if (name == "hr")
            {
                newBlock(6);
                block.runs.push_back({ "────────────────────", 0, -1 });
                newBlock(6);
            }
            else if (name == "pre")
            {
                newBlock(4);
                pre = !closing;
                block.pre = pre;
            }
            else if (name == "b" || name == "strong" || name == "th")
            {
                flushWord();
                bold = std::max(0, bold + (closing ? -1 : 1));
            }
            else if (name == "td")
            {
                flushWord();
                pendingSpace = true;
            }
            else if (name == "a")
            {
                flushWord();

                if (closing)
                {
                    link = -1;
                }
                else
                {
                    std::string href = Resolve(baseUrl, Decode(attribute("href")));

                    if (!href.empty())
                    {
                        webLinks.push_back(href);
                        link = (int)webLinks.size() - 1;
                    }
                }
            }
            else if (name == "img" && !closing)
            {
                std::string src = Resolve(baseUrl, Decode(attribute("src")));
                if (src.empty()) src = Resolve(baseUrl, Decode(attribute("data-src")));
                std::string alt = Decode(attribute("alt"));

                flushWord();

                if ((src.starts_with("http://") || src.starts_with("https://")) && webImages.size() < 24)
                {
                    webImages.push_back({ src, {}, 0, 0 });
                    block.runs.push_back({ alt, 0, link, (int)webImages.size() - 1, -1, pendingSpace });
                    pendingSpace = true;
                }
                else if (!alt.empty())
                {
                    block.runs.push_back({ "[" + alt + "]", 0, link, -1, -1, pendingSpace });
                    pendingSpace = true;
                }
            }
            else if (!closing && (name == "select" || name == "iframe" || name == "video" || name == "audio" || name == "canvas" ||
                rest.find(" hidden") != std::string::npos || Lower(rest).find("display:none") != std::string::npos ||
                Lower(rest).find("display: none") != std::string::npos ))
            {
                // скрытое и непоказываемое — пропустить до закрывающего тега
                if (rest.back() != '/')
                {
                    size_t stop = lowerBody.find("</" + name, i);
                    i = stop == std::string::npos ? i : closeAfter(stop);
                }
            }
            else if (name == "form")
            {
                newBlock(4);
                if (closing)
                {
                    currentForm = -1;
                }
                else
                {
                    std::string action = attribute("action");

                    webForms.push_back({ action.empty() ? url : Resolve(baseUrl, Decode(action)), Lower(attribute("method")) });
                    currentForm = (int)webForms.size() - 1;
                }
            }
            else if ((name == "input" || name == "button") && !closing)
            {
                std::string value = Decode(attribute("value"));
                std::string type = Lower(attribute("type"));

                if (type.empty())
                {
                    type = name == "button" ? "submit" : "text";
                }

                WebField field{ currentForm, Decode(attribute("name")), value, type };

                if (type == "hidden" || ((type == "checkbox" || type == "radio") && Lower(rest).find("checked") != std::string::npos))
                {
                    field.type = "hidden";
                    webFields.push_back(field);
                }
                else if (type == "text" || type == "search" || type == "email" || type == "url" || type == "number" || type == "password" || type == "tel")
                {
                    flushWord();
                    field.type = type == "password" ? "password" : "text";
                    webFields.push_back(field);
                    block.runs.push_back({ "", 0, -1, -1, (int)webFields.size() - 1 });
                }
                else if (type == "submit" || type == "image" || (type == "button" && currentForm >= 0))
                {
                    flushWord();
                    field.type = "submit";
                    webFields.push_back(field);

                    // у <button> подпись — текст внутри
                    std::string label = value;

                    if (name == "button")
                    {
                        size_t stop = lowerBody.find("</button", i);

                        if (stop != std::string::npos)
                        {
                            std::string inner = body.substr(i, stop - i);
                            std::string plain;
                            bool inTag = false;

                            for (char ch : inner)
                            {
                                if (ch == '<') inTag = true;
                                else if (ch == '>') inTag = false;
                                else if (!inTag && ch != '\n' && ch != '\r') plain += ch;
                            }

                            while (!plain.empty() && plain.front() == ' ') plain.erase(plain.begin());
                            while (!plain.empty() && plain.back() == ' ') plain.pop_back();

                            if (!plain.empty()) label = plain;
                            i = closeAfter(stop);
                        }
                    }

                    if (label.empty())
                    {
                        label = Lang::Tr("Search");
                    }

                    block.runs.push_back({ " " + Decode(label) + " ", 1, -1, -1, (int)webFields.size() - 1 });
                }
            }
            else if (name == "textarea" && !closing)
            {
                size_t stop = lowerBody.find("</textarea", i);

                flushWord();
                webFields.push_back({ currentForm, Decode(attribute("name")), stop == std::string::npos ? "" : body.substr(i, stop - i), "text" });
                block.runs.push_back({ "", 0, -1, -1, (int)webFields.size() - 1 });
                i = stop == std::string::npos ? i : closeAfter(stop);
            }

            continue;
        }

        if (c == '&' && !plainText)
        {
            size_t semi = body.find(';', i);

            if (semi != std::string::npos && semi - i < 10)
            {
                uint32_t code = Entity(body.substr(i + 1, semi - i - 1));

                if (code)
                {
                    addChar(code == 0xA0 ? ' ' : code);
                    i = semi + 1;
                    continue;
                }
            }
        }

        const unsigned char u = (unsigned char)body[i++];
        int extra = u >= 0xF0 && u <= 0xF4 ? 3 : u >= 0xE0 && u <= 0xEF ? 2 : u >= 0xC2 && u <= 0xDF ? 1 : 0;
        uint32_t code = extra ? u & ((1u << (6 - extra)) - 1u) : u < 128 ? u : 0xFFFD;
        for (int k = 0; k < extra; ++k)
        {
            if (i >= n || ((uint8_t)body[i] & 0xC0) != 0x80)
            {
                code = 0xFFFD;
                break;
            }
            code = (code << 6) | ((uint8_t)body[i++] & 0x3F);
        }
        const uint32_t minCode = extra == 3 ? 0x10000 : extra == 2 ? 0x800 : extra == 1 ? 0x80 : 0;
        if (code < minCode || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) code = 0xFFFD;
        addChar(code);
    }

    newBlock(0);

    if (webTitle.empty())
    {
        webTitle = url;
    }

    // картинки страницы — в фоне
    if (!webImages.empty())
    {
        auto job = std::make_shared<WebImageJob>();
        std::vector<std::string> urls;

        for (const WebImage& im : webImages)
        {
            urls.push_back(im.url);
        }

        webImageJob = job;

        std::thread([job, urls]
            {
                for (size_t k = 0; k < urls.size() && !job->stop; k++)
                {
                    PcHttpResult r = PcHttpGet(urls[k]);
                    WebImage im;

                    std::vector<uint8_t> bytes(r.body.begin(), r.body.end());

                    if (!r.ok || !PcMedia::DecodeImage(bytes, im.w, im.h, im.px) || im.w <= 0)
                    {
                        continue;
                    }

                    if (im.w > 480)
                    {
                        int nw = 480, nh = std::max(1, im.h * 480 / im.w);
                        std::vector<uint32_t> small((size_t)nw * nh);

                        for (int yy = 0; yy < nh; yy++)
                        {
                            for (int xx = 0; xx < nw; xx++)
                            {
                                small[(size_t)yy * nw + xx] = im.px[(size_t)(yy * im.h / nh) * im.w + xx * im.w / nw];
                            }
                        }

                        im.px = std::move(small);
                        im.w = nw;
                        im.h = nh;
                    }

                    std::lock_guard<std::mutex> lock(job->lock);
                    job->ready.push_back({ (int)k, std::move(im) });
                }
            }).detach();
    }
}


void PcCoreGui::BrowserLayout(int width)
{
    PcGuiFont::PlainScope plain;
    PcGuiText::Utf8Scope utf8;
    webLines.clear();
    webLayoutWidth = width;
    width = std::max(1, width);

    const int space = TextWidth(" ");
    for (const WebBlock& block : webBlocks)
    {
        if (block.gapBefore && !webLines.empty())
        {
            WebLine gap;
            gap.height = block.gapBefore;
            webLines.push_back(std::move(gap));
        }

        const int indent = std::min(block.indent, width / 3);
        const int contentWidth = width - indent;
        WebLine line;
        int x = indent;
        auto push = [&]()
        {
            webLines.push_back(std::move(line));
            line = WebLine();
            x = indent;
        };

        for (const WebRun& run : block.runs)
        {
            int spacing = run.spaceBefore && x > indent ? space : 0;
            if (run.field >= 0 && webFields[(size_t)run.field].type != "submit")
            {
                const int fieldWidth = std::min(240, contentWidth);
                if (x > indent && x + spacing + fieldWidth > width) { push(); spacing = 0; }
                line.words.push_back({ {}, x + spacing, fieldWidth, 0, -1, -1, run.field });
                line.height = std::max(line.height, 24);
                x += spacing + fieldWidth + space;
                continue;
            }

            if (run.image >= 0)
            {
                const auto& image = webImages[(size_t)run.image];
                if (!image.px.empty())
                {
                    const int iw = std::min(image.w, contentWidth);
                    if (x > indent && x + spacing + iw > width) { push(); spacing = 0; }
                    line.words.push_back({ {}, x + spacing, iw, 0, run.link, run.image });
                    line.height = std::max(line.height, std::max(1, image.h * iw / image.w) + 4);
                    x += spacing + iw;
                    continue;
                }
                if (run.text.empty()) continue;
            }

            const std::string text = run.image >= 0 ? "[" + run.text + "]" : run.text;
            auto emit = [&](const std::string& part, int advance)
            {
                line.height = std::max(line.height, run.field >= 0 ? 24 : run.style == 3 ? 22 : 18);
                line.words.push_back({ part, x + spacing, advance, run.style, run.link, -1, run.field });
                x += spacing + advance;
                spacing = 0;
            };

            for (size_t at = 0; at < text.size();)
            {
                // Ограничиваем размер измеряемой строки и не разрезаем UTF-8.
                size_t end = std::min(text.size(), at + (size_t)std::max(4, contentWidth));
                while (end < text.size() && ((uint8_t)text[end] & 0xC0) == 0x80) --end;
                std::string part = text.substr(at, end - at);
                int advance = TextWidth(part, run.style);
                if (x > indent && x + spacing + advance > width)
                {
                    push();
                    spacing = 0;
                }
                while (advance > contentWidth && end > at + 1)
                {
                    size_t cut = at + (end - at) * (size_t)contentWidth / (size_t)advance;
                    cut = std::clamp(cut, at + 1, end - 1);
                    while (cut > at && ((uint8_t)text[cut] & 0xC0) == 0x80) --cut;
                    if (cut == at) break;
                    end = cut;
                    part = text.substr(at, end - at);
                    advance = TextWidth(part, run.style);
                }
                emit(part, advance);
                at = end;
                if (at < text.size()) push();
            }
        }
        push();
    }
}


void PcCoreGui::DrawBrowser(int x, int y, int w, int h)
{
    // панель: назад, домой, обновить, адрес, перейти
    DrawButton(x + 2, y + 2, 26, 24, "<", false);
    appButtons.push_back({ x + 2, y + 2, 26, 24, CmdBrowser + BrBack, "<" });
    DrawButton(x + 32, y + 2, 26, 24, "\x7F", false);
    appButtons.push_back({ x + 32, y + 2, 26, 24, CmdBrowser + BrHome, "Home" });
    DrawButton(x + 62, y + 2, 26, 24, "\x0F", webJob != nullptr);
    appButtons.push_back({ x + 62, y + 2, 26, 24, CmdBrowser + BrReload, "Reload" });

    int goW = std::max(40, TextWidth("Go") + 16);
    int ax = x + 94;
    int aw = w - 94 - goW - 8;

    Fill(ax, y + 2, aw, 24, White);
    Fill(ax, y + 2, aw, 1, browserEditing ? Navy : 0xA9B3C1);
    Fill(ax, y + 25, aw, 1, browserEditing ? Navy : 0xA9B3C1);
    Fill(ax, y + 2, 1, 24, browserEditing ? Navy : 0xA9B3C1);
    Fill(ax + aw - 1, y + 2, 1, 24, browserEditing ? Navy : 0xA9B3C1);

    {
        PcGuiFont::PlainScope plain;

        std::string shown = Lang::ToScreen(browserEditing ? browserInput : (browserUrl == "about:home" ? std::string("Dimobox  \xB7  ") + Lang::Tr("Home") : browserUrl));

        // адрес — строго внутри своего поля
        int clipX = textClipX, clipY = textClipY, clipW = textClipW, clipH = textClipH;

        textClipX = ax + 2;
        textClipY = y + 3;
        textClipW = aw - 4;
        textClipH = 22;

        while (TextWidth(shown) > aw - 14 && shown.size() > 1)
        {
            shown.erase(0, 1);
        }

        Text(ax + 5, y + 6, shown, browserEditing ? Black : 0x3A4658);

        if (browserEditing && (NowMs() / 500) % 2 == 0)
        {
            Fill(ax + 6 + TextWidth(shown), y + 6, 1, 16, Black);
        }

        textClipX = clipX;
        textClipY = clipY;
        textClipW = clipW;
        textClipH = clipH;
    }

    appButtons.push_back({ ax, y + 2, aw, 24, CmdBrowser + BrAddress, "address" });

    DrawButton(x + w - goW - 2, y + 2, goW, 24, "Go", false);
    appButtons.push_back({ x + w - goW - 2, y + 2, goW, 24, CmdBrowser + BrGo, "Go" });

    // страница
    int px = x + 2, py = y + 30, pw = w - 20, ph = h - 30 - 20;

    Fill(px, py, pw, ph, White);
    Fill(px, py, pw, 1, 0xC5CDD8);

    webViewX = px + 8;
    webViewY = py + 4;
    webViewW = pw - 16;
    webViewH = ph - 8;

    if (!webImage.empty())
    {
        webThumb = 0;
        Fill(px, py, pw, ph, 0x101418);
        DrawImageFit(webImage, webImageW, webImageH, px, py, pw, ph);

        int bw = TextWidth("Set as wallpaper") + 20;

        DrawButton(px + pw - bw - 8, py + 8, bw, 24, "Set as wallpaper", false);
        appButtons.push_back({ px + pw - bw - 8, py + 8, bw, 24, CmdBrowser + BrWallpaper, "wallpaper" });

        PcGuiFont::PlainScope plain;
        PcGuiText::Utf8Scope utf8;
        Text(x + 4, y + h - 18, webTitle, 0x4A5568);
        return;
    }

    if (webLayoutWidth != webViewW)
    {
        BrowserLayout(webViewW);
    }

    int total = 0;

    for (const WebLine& l : webLines)
    {
        total += l.height;
    }

    webScroll = std::clamp(webScroll, 0, std::max(0, total - webViewH));

    int oldX = textClipX, oldY = textClipY, oldW = textClipW, oldH = textClipH;

    textClipX = px;
    textClipY = py + 1;
    textClipW = pw;
    textClipH = ph - 1;

    {
        PcGuiFont::PlainScope plain;
        PcGuiText::Utf8Scope utf8;
        int ly = webViewY - webScroll;

        for (const WebLine& l : webLines)
        {
            if (ly + l.height >= py && ly < py + ph)
            {
                for (const WebWord& word : l.words)
                {
                    int wx = webViewX + word.x;
                    uint32_t color = word.link >= 0 ? Link : (word.style == 3 ? 0x12305E : Black);

                    if (word.field >= 0)
                    {
                        const WebField& f = webFields[(size_t)word.field];
                        int fy = ly + (l.height - 22) / 2;

                        if (f.type == "submit")
                        {
                            Fill(wx - 2, fy, word.width + 4, 22, 0xDDE4EE);
                            Fill(wx - 2, fy + 21, word.width + 4, 1, 0x8A96A8);
                            Fill(wx + word.width + 1, fy, 1, 22, 0x8A96A8);
                            TextStyle(wx, fy + 3, word.text, Black, 1);
                            continue;
                        }

                        bool focused = word.field == webFieldFocus;
                        std::string shown = f.type == "password" ? std::string(f.value.size(), '*') : f.value;

                        Fill(wx, fy, word.width, 22, focused ? Navy : 0x8A96A8);
                        Fill(wx + 1, fy + 1, word.width - 2, 20, White);

                        // хвост текста, если не помещается
                        while (!shown.empty() && TextWidth(shown) > word.width - 10)
                        {
                            size_t next = 1;
                            while (next < shown.size() && ((uint8_t)shown[next] & 0xC0) == 0x80) ++next;
                            shown.erase(0, next);
                        }

                        Text(wx + 4, fy + 3, shown, Black);

                        if (focused && (NowMs() / 500) % 2 == 0)
                        {
                            Fill(wx + 5 + TextWidth(shown), fy + 4, 1, 14, Black);
                        }

                        continue;
                    }

                    if (word.image >= 0)
                    {
                        const WebImage& im = webImages[(size_t)word.image];
                        const int imageHeight = std::max(1, im.h * word.width / im.w);
                        DrawImageFit(im.px, im.w, im.h, wx, ly + 2, word.width, imageHeight, true);
                        continue;
                    }

                    TextStyle(wx, ly + (l.height - 18) / 2 + 1, word.text, color, word.style);

                    if (word.link >= 0 && ly + l.height - 3 > py && ly + l.height - 3 < py + ph)
                    {
                        Fill(wx, ly + l.height - 3, word.width, 1, Link);
                    }
                }
            }

            ly += l.height;
        }
    }

    textClipX = oldX;
    textClipY = oldY;
    textClipW = oldW;
    textClipH = oldH;

    // полоса прокрутки
    int sx = x + w - 16;

    Fill(sx, py, 14, ph, 0xE3E7EC);
    DrawButton(sx, py, 14, 16, "\x1E", false);
    appButtons.push_back({ sx, py, 14, 16, CmdBrowser + BrUp, "up" });
    DrawButton(sx, py + ph - 16, 14, 16, "\x1F", false);
    appButtons.push_back({ sx, py + ph - 16, 14, 16, CmdBrowser + BrDown, "down" });

    webBarX = sx;
    webBarY = py + 17;
    webBarH = ph - 34;
    webTotal = total;
    webThumb = 0;

    if (total > webViewH)
    {
        int track = ph - 34;
        int thumb = std::max(16, track * webViewH / total);
        int ty = py + 17 + (track - thumb) * webScroll / std::max(1, total - webViewH);

        webThumb = thumb;
        Fill(sx + 2, ty, 10, thumb, webThumbDrag ? 0x6E7C90 : 0x9AA6B6);
    }

    // строка состояния
    PcGuiFont::PlainScope plain;
    const std::string state = webJob ? "Loading..." : webStatus;
    const std::string line = webTitle + (state.empty() ? "" : "   |   " + state);
    PcGuiText::Utf8Scope utf8;
    const int oldStatusWidth = textClipW;
    textClipX = x + 4;
    textClipY = y + h - 19;
    textClipW = std::max(0, w - 8);
    textClipH = 18;
    Text(x + 4, y + h - 18, line, 0x4A5568);
    textClipX = oldX;
    textClipY = oldY;
    textClipW = oldStatusWidth;
    textClipH = oldH;
}


void PcCoreGui::BrowserCommand(int command)
{
    switch (command)
    {
    case BrBack:
        // сервер мог перенаправить (адрес страницы стал другим) — пропустить записи, совпадающие с текущей
        while (!browserHistory.empty() && browserHistory.back() == browserUrl)
        {
            browserHistory.pop_back();
        }

        if (!browserHistory.empty())
        {
            std::string url = browserHistory.back();
            browserHistory.pop_back();
            BrowserOpen(url, false);
        }
        break;

    case BrHome:
        BrowserOpen("about:home");
        break;

    case BrReload:
        BrowserOpen(browserUrl, false);
        break;

    case BrGo:
        BrowserOpen(browserEditing ? browserInput : browserUrl, true);
        break;

    case BrAddress:
        if (!browserEditing)
        {
            browserEditing = true;
            browserInput = browserUrl == "about:home" ? "" : browserUrl;
        }
        break;

    case BrUp:
        webScroll -= 54;
        break;

    case BrDown:
        webScroll += 54;
        break;

    case BrWallpaper:
        if (!webImage.empty())
        {
            SetWallpaper(webImage, webImageW, webImageH, true);
            webStatus = "Desktop wallpaper changed";
        }
        break;
    }

    dirty = true;
}


void PcCoreGui::BrowserPoints(int& backX, int& backY, int& homeX, int& homeY, int& barX, int& barY, int& barH) const
{
    int x, y, w, h;

    Client((int)App::Browser, x, y, w, h);

    backX = x + 2 + 13;
    backY = y + 2 + 12;
    homeX = x + 32 + 13;
    homeY = backY;
    barX = webBarX + 7;
    barY = webBarY;
    barH = webBarH;
}


// колесо мыши: 3 строки (54 точки) на щелчок колеса
void PcCoreGui::BrowserWheel(int steps)
{
    webScroll = (int)std::clamp<int64_t>((int64_t)webScroll + (int64_t)steps * 54, 0, std::max(0, webTotal - webViewH));
    dirty = true;
}


// полоса прокрутки: нажатие на ползунок — перетаскивание (страница идёт за мышью), на дорожку — ползунок туда же;
// true — мышь занята полосой
bool PcCoreGui::BrowserBarMouse(int x, int y, bool leftDown, bool held)
{
    int range = webTotal - webViewH;

    if (webThumbDrag)
    {
        if (!held)
        {
            webThumbDrag = false;
            dirty = true;
            return true;
        }

        if (range > 0 && webBarH > webThumb)
        {
            webScroll = std::clamp((y - webThumbGrab - webBarY) * range / (webBarH - webThumb), 0, range);
            dirty = true;
        }

        return true;
    }

    if (!leftDown || webThumb <= 0 || range <= 0 || WindowAt(x, y) != (int)App::Browser ||
        x < webBarX || x >= webBarX + 14 || y < webBarY || y >= webBarY + webBarH)
    {
        return false;
    }

    int ty = webBarY + (webBarH - webThumb) * webScroll / range;

    // мимо ползунка — он встаёт серединой под мышь
    webThumbGrab = (y >= ty && y < ty + webThumb) ? y - ty : webThumb / 2;
    webScroll = std::clamp((y - webThumbGrab - webBarY) * range / std::max(1, webBarH - webThumb), 0, range);
    webThumbDrag = true;
    dirty = true;
    return true;
}


void PcCoreGui::BrowserClick(int x, int y)
{
    if (x < webViewX - 8 || y < webViewY || x >= webViewX + webViewW + 8 || y >= webViewY + webViewH)
    {
        return;
    }

    browserEditing = false;
    webFieldFocus = -1;

    int ly = webViewY - webScroll;

    for (const WebLine& l : webLines)
    {
        if (y >= ly && y < ly + l.height)
        {
            for (const WebWord& word : l.words)
            {
                int wx = webViewX + word.x;

                if (word.field >= 0 && x >= wx - 2 && x < wx + word.width + 4)
                {
                    if (webFields[(size_t)word.field].type == "submit")
                    {
                        BrowserSubmit(webFields[(size_t)word.field].form, word.field);
                    }
                    else
                    {
                        webFieldFocus = word.field;
                    }

                    return;
                }

                if (word.link >= 0 && x >= wx - 2 && x < wx + word.width + 4 && word.link < (int)webLinks.size())
                {
                    BrowserOpen(webLinks[(size_t)word.link]);
                    return;
                }
            }

            return;
        }

        ly += l.height;
    }
}


bool PcCoreGui::BrowserKey(uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    dirty = true;

    // поле формы на странице
    if (webFieldFocus >= 0 && webFieldFocus < (int)webFields.size())
    {
        std::string& v = webFields[(size_t)webFieldFocus].value;

        if (ascii == 13)
        {
            BrowserSubmit(webFields[(size_t)webFieldFocus].form, -1);
        }
        else if (ascii == 27)
        {
            webFieldFocus = -1;
        }
        else if (ascii == 8)
        {
            while (!v.empty() && ((unsigned char)v.back() & 0xC0) == 0x80)
            {
                v.pop_back();
            }

            if (!v.empty())
            {
                v.pop_back();
            }
        }
        else if (ascii >= 32 && ascii < 127 && v.size() < 2000)
        {
            v += (char)ascii;
        }

        return true;
    }

    if (browserEditing)
    {
        if (ascii == 13)
        {
            BrowserOpen(browserInput);
        }
        else if (ascii == 27)
        {
            browserEditing = false;
        }
        else if (ascii == 8)
        {
            // удалить последний символ UTF-8 целиком
            while (!browserInput.empty() && ((unsigned char)browserInput.back() & 0xC0) == 0x80)
            {
                browserInput.pop_back();
            }

            if (!browserInput.empty())
            {
                browserInput.pop_back();
            }
        }
        else if (ascii >= 32 && ascii < 127 && browserInput.size() < 1000)
        {
            browserInput += (char)ascii;
        }

        return true;
    }

    int page = std::max(18, webViewH - 36);

    switch (scan)
    {
    case 0x48: webScroll -= 36; return true;
    case 0x50: webScroll += 36; return true;
    case 0x49: webScroll -= page; return true;
    case 0x51: webScroll += page; return true;
    case 0x47: webScroll = 0; return true;
    case 0x4F: webScroll = 1 << 28; return true;
    case 0x3F: BrowserOpen(browserUrl, false); return true;         // F5
    default: break;
    }

    if (ascii == 8)
    {
        BrowserCommand(BrBack);
    }
    else if (ascii == 9 || ascii == ' ')
    {
        if (ascii == ' ')
        {
            webScroll += page;
        }
        else
        {
            BrowserCommand(BrAddress);
        }
    }
    else if (ascii >= 33 && ascii < 127)
    {
        // набор с клавиатуры сразу идёт в адресную строку
        browserEditing = true;
        browserInput = std::string(1, (char)ascii);
    }

    return true;
}



// ============================================================
// Рисование
// ============================================================

namespace
{
    const uint32_t Palette[16] =
    {
        0x1C2430, 0x7F8C9D, 0xFFFFFF, 0xC0392B, 0xE67E22, 0xF1C40F, 0x27AE60, 0x16A085,
        0x2980B9, 0x2C3E91, 0x8E44AD, 0xD35486, 0x795548, 0xA3E4D7, 0xFAD7A0, 0x5DADE2,
    };
}


void PcCoreGui::DrawPaint(int x, int y, int w, int h)
{
    // палитра и толщина
    for (int i = 0; i < 16; i++)
    {
        int bx = x + 2 + i * 22;

        Fill(bx, y + 3, 20, 20, Palette[i] == paintColor ? Navy : 0x9AA4B2);
        Fill(bx + 2, y + 5, 16, 16, Palette[i]);
        appButtons.push_back({ bx, y + 3, 20, 20, CmdPaint + i, "color" });
    }

    int sx = x + 2 + 16 * 22 + 6;
    static const int sizes[3] = { 1, 3, 7 };

    for (int i = 0; i < 3; i++)
    {
        DrawButton(sx + i * 26, y + 2, 24, 22, "", paintSize == sizes[i]);
        Fill(sx + i * 26 + 12 - sizes[i] / 2, y + 13 - sizes[i] / 2, sizes[i], sizes[i], Black);
        appButtons.push_back({ sx + i * 26, y + 2, 24, 22, CmdPaint + 20 + i, "size" });
    }

    int cx = sx + 3 * 26 + 6;

    if (cx + 60 < x + w)
    {
        int bw = std::min(64, x + w - cx - 2);

        DrawButton(cx, y + 2, bw, 22, "Clear", false);
        appButtons.push_back({ cx, y + 2, bw, 22, CmdPaint + 30, "Clear" });
    }

    // холст
    paintX = x + 2;
    paintY = y + 28;

    int cw = w - 4;
    int ch = h - 28 - 2;

    if (cw != paintW || ch != paintH)
    {
        std::vector<uint32_t> old = std::move(paintCanvas);
        int ow = paintW, oh = paintH;

        paintCanvas.assign((size_t)std::max(1, cw) * std::max(1, ch), White);

        for (int yy = 0; yy < std::min(oh, ch); yy++)
        {
            for (int xx = 0; xx < std::min(ow, cw); xx++)
            {
                paintCanvas[(size_t)yy * cw + xx] = old[(size_t)yy * ow + xx];
            }
        }

        paintW = cw;
        paintH = ch;
    }

    uint32_t* fb = Frame();

    for (int yy = 0; yy < paintH; yy++)
    {
        int fy = paintY + yy;

        if (fy < 0 || fy >= height)
        {
            continue;
        }

        for (int xx = 0; xx < paintW; xx++)
        {
            int fx = paintX + xx;

            if (fx >= 0 && fx < width)
            {
                fb[(size_t)fy * width + fx] = paintCanvas[(size_t)yy * paintW + xx];
            }
        }
    }
}


void PcCoreGui::PaintMouse(int x, int y, bool down)
{
    int cx = x - paintX;
    int cy = y - paintY;

    if (down && (cx < 0 || cy < 0 || cx >= paintW || cy >= paintH))
    {
        paintLastX = paintLastY = -1;
        return;
    }

    auto dot = [&](int px, int py)
    {
        int r = paintSize / 2;

        for (int dy = -r; dy <= r; dy++)
        {
            for (int dx = -r; dx <= r; dx++)
            {
                if (dx * dx + dy * dy > r * r + r)
                {
                    continue;
                }

                int qx = px + dx, qy = py + dy;

                if (qx >= 0 && qy >= 0 && qx < paintW && qy < paintH)
                {
                    paintCanvas[(size_t)qy * paintW + qx] = paintColor;
                }
            }
        }
    };

    if (down || paintLastX < 0)
    {
        dot(cx, cy);
    }
    else
    {
        // линия от прошлой точки
        int x0 = paintLastX, y0 = paintLastY;
        int dx = std::abs(cx - x0), dy = -std::abs(cy - y0);
        int stepX = x0 < cx ? 1 : -1, stepY = y0 < cy ? 1 : -1;
        int err = dx + dy;

        for (int guard = 0; guard < 4096; guard++)
        {
            dot(x0, y0);

            if (x0 == cx && y0 == cy)
            {
                break;
            }

            int e2 = 2 * err;

            if (e2 >= dy) { err += dy; x0 += stepX; }
            if (e2 <= dx) { err += dx; y0 += stepY; }
        }
    }

    paintLastX = cx;
    paintLastY = cy;
    dirty = true;
}


void PcCoreGui::PaintCommand(int command)
{
    static const int sizes[3] = { 1, 3, 7 };

    if (command >= 0 && command < 16)
    {
        paintColor = Palette[command];
    }
    else if (command >= 20 && command < 23)
    {
        paintSize = sizes[command - 20];
    }
    else if (command == 30)
    {
        std::fill(paintCanvas.begin(), paintCanvas.end(), White);
    }

    dirty = true;
}



// ============================================================
// Часы
// ============================================================

void PcCoreGui::DrawClock(int x, int y, int w, int h)
{
    std::time_t now = host.Time();
    std::tm t = {};

    localtime_s(&t, &now);

    int r = std::min(w, h - 90) / 2 - 8;
    int cx = x + w / 2;
    int cy = y + 8 + r;

    // циферблат
    for (int yy = -r; yy <= r; yy++)
    {
        for (int xx = -r; xx <= r; xx++)
        {
            int d = xx * xx + yy * yy;

            if (d <= r * r)
            {
                Fill(cx + xx, cy + yy, 1, 1, d > (r - 3) * (r - 3) ? 0x2F6FD0 : 0xFAFBFD);
            }
        }
    }

    for (int i = 0; i < 60; i++)
    {
        double a = i * 3.14159265 / 30;
        int len = i % 5 ? 3 : 8;

        for (int k = 0; k < len; k++)
        {
            int px = cx + (int)std::lround(std::sin(a) * (r - 6 - k));
            int py = cy - (int)std::lround(std::cos(a) * (r - 6 - k));

            Fill(px, py, i % 5 ? 1 : 2, i % 5 ? 1 : 2, 0x3A4658);
        }
    }

    auto hand = [&](double angle, int length, int thick, uint32_t color)
    {
        for (int k = -6; k < length; k++)
        {
            int px = cx + (int)std::lround(std::sin(angle) * k);
            int py = cy - (int)std::lround(std::cos(angle) * k);

            Fill(px - thick / 2, py - thick / 2, thick, thick, color);
        }
    };

    double sec = t.tm_sec;
    double min = t.tm_min + sec / 60;
    double hour = (t.tm_hour % 12) + min / 60;

    hand(hour * 3.14159265 / 6, r * 5 / 10, 4, 0x1C2430);
    hand(min * 3.14159265 / 30, r * 8 / 10, 3, 0x1C2430);
    hand(sec * 3.14159265 / 30, r * 9 / 10, 1, 0xE0533D);
    Fill(cx - 3, cy - 3, 6, 6, 0xE0533D);

    char text[64];

    std::snprintf(text, sizeof(text), "%02d:%02d:%02d", t.tm_hour, t.tm_min, t.tm_sec);
    TextStyle(x + w / 2 - TextWidth(text, 3) / 2, cy + r + 10, text, Black, 3);

    std::snprintf(text, sizeof(text), "%02d.%02d.%04d", t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
    Text(x + w / 2 - TextWidth(text) / 2, cy + r + 32, text, 0x4A5568);
}



// ============================================================
// Змейка
// ============================================================

namespace
{
    const int SnakeCols = 24;
    const int SnakeRows = 18;
    const int SnakeCell = 14;
}


void PcCoreGui::SnakeReset()
{
    snake.clear();

    for (int i = 0; i < 4; i++)
    {
        snake.push_back({ 8 - i, SnakeRows / 2 });
    }

    snakeDir = snakeNextDir = 0;
    snakeQueue[0] = snakeQueue[1] = -1;
    snakeScore = 0;
    snakeOver = false;
    snakeStepMs = NowMs();

    static std::mt19937 rng((unsigned)NowMs());

    do
    {
        snakeFood = { (int)(rng() % SnakeCols), (int)(rng() % SnakeRows) };
    } while (std::find(snake.begin(), snake.end(), snakeFood) != snake.end());

    dirty = true;
}


void PcCoreGui::SnakeTick()
{
    uint64_t now = NowMs();

    // пауза, когда окно не в фокусе: после возврата змейка не «прыгает»
    if (!windows[(int)App::Snake].open || snakeOver || snake.empty() || focus != (int)App::Snake)
    {
        snakeStepMs = now;
        return;
    }

    uint64_t period = (uint64_t)std::max(70, 150 - snakeScore * 3);

    if (now - snakeStepMs < period)
    {
        return;
    }

    // ровный шаг: от прошлого шага, а не от «сейчас» (не больше одного шага за такт)
    snakeStepMs = now - snakeStepMs > period * 3 ? now : snakeStepMs + period;

    // очередь из двух нажатий: быстрый поворот «вверх, влево» не теряется; разворот на месте запрещён
    if (snakeQueue[0] >= 0)
    {
        if ((snakeQueue[0] ^ snakeDir) != 2 && snakeQueue[0] != snakeDir)
        {
            snakeDir = snakeQueue[0];
        }

        snakeQueue[0] = snakeQueue[1];
        snakeQueue[1] = -1;
    }

    static const int dx[4] = { 1, 0, -1, 0 };
    static const int dy[4] = { 0, 1, 0, -1 };

    std::pair<int, int> head = { snake[0].first + dx[snakeDir], snake[0].second + dy[snakeDir] };

    bool hit = head.first < 0 || head.second < 0 || head.first >= SnakeCols || head.second >= SnakeRows ||
        std::find(snake.begin(), snake.end() - 1, head) != snake.end() - 1;

    if (hit)
    {
        snakeOver = true;
        snakeBest = std::max(snakeBest, snakeScore);
        PlayNote(330, 120, 0.5);
        PlayNote(220, 260, 0.5);
        dirty = true;
        return;
    }

    snake.insert(snake.begin(), head);

    if (head == snakeFood)
    {
        snakeScore++;
        PlayNote(1047, 45, 0.35);

        static std::mt19937 rng((unsigned)NowMs() ^ 0x5EED);

        do
        {
            snakeFood = { (int)(rng() % SnakeCols), (int)(rng() % SnakeRows) };
        } while (std::find(snake.begin(), snake.end(), snakeFood) != snake.end());
    }
    else
    {
        snake.pop_back();
    }

    dirty = true;
}


bool PcCoreGui::SnakeKey(uint16_t key)
{
    uint8_t ascii = (uint8_t)key;
    uint8_t scan = (uint8_t)(key >> 8);

    int dir = -1;

    switch (scan)
    {
    case 0x4D: dir = 0; break;
    case 0x50: dir = 1; break;
    case 0x4B: dir = 2; break;
    case 0x48: dir = 3; break;
    default:
        if (ascii == 'n' || ascii == 'N' || (snakeOver && (ascii == ' ' || ascii == 13)))
        {
            SnakeReset();
        }
        break;
    }

    if (dir >= 0)
    {
        if (snakeQueue[0] < 0) snakeQueue[0] = dir;
        else if (snakeQueue[1] < 0 && snakeQueue[0] != dir) snakeQueue[1] = dir;
    }

    return true;
}


void PcCoreGui::DrawSnake(int x, int y, int w, int h)
{
    (void)h;

    char text[160];

    std::snprintf(text, sizeof(text), "%s: %d   %s: %d", Lang::Tr("Score"), snakeScore, Lang::Tr("Best"), snakeBest);
    Text(x + 4, y + 4, Lang::ToScreen(text), Black);

    DrawButton(x + w - 64, y + 2, 60, 22, "New", false);
    appButtons.push_back({ x + w - 64, y + 2, 60, 22, CmdSnakeNew, "New" });

    int gx = x + (w - SnakeCols * SnakeCell) / 2;
    int gy = y + 30;

    Fill(gx - 2, gy - 2, SnakeCols * SnakeCell + 4, SnakeRows * SnakeCell + 4, 0x2E7D32);
    Fill(gx, gy, SnakeCols * SnakeCell, SnakeRows * SnakeCell, 0xE8F5E9);

    Fill(gx + snakeFood.first * SnakeCell + 3, gy + snakeFood.second * SnakeCell + 3, SnakeCell - 6, SnakeCell - 6, 0xE53935);

    for (size_t i = 0; i < snake.size(); i++)
    {
        uint32_t color = i == 0 ? 0x1B5E20 : 0x43A047;

        Fill(gx + snake[i].first * SnakeCell + 1, gy + snake[i].second * SnakeCell + 1, SnakeCell - 2, SnakeCell - 2, color);
    }

    if (snakeOver)
    {
        std::string msg = Lang::ToScreen(Lang::Tr(snake.empty() ? "Arrows: move, N: new game" : "Game over - press N"));

        Fill(gx + 20, gy + SnakeRows * SnakeCell / 2 - 14, SnakeCols * SnakeCell - 40, 28, 0x1C2430);
        Text(gx + SnakeCols * SnakeCell / 2 - TextWidth(msg) / 2, gy + SnakeRows * SnakeCell / 2 - 8, msg, White);
    }
}



// ============================================================
// Звук через Intel HD Audio: ноты мелодий и файлы .WAV
// ============================================================

void PcCoreGui::PlayNote(int freq, int ms, double level)
{
    if (!host.HasPcm())
    {
        // динамик PC: нота выключится сама (иначе писк не прекращается — так было со змейкой)
        Tone(freq);
        toneOffMs = freq > 0 ? NowMs() + (uint64_t)ms : 0;
        return;
    }

    if (freq <= 0 || ms <= 0)
    {
        return;
    }

    // тон с обертонами и затуханием (как у электропианино), 44,1 кГц
    const int rate = 44100;
    int count = rate * ms / 1000;
    std::vector<int16_t> pcm((size_t)count);

    for (int i = 0; i < count; i++)
    {
        double t = (double)i / rate;
        double a = std::min(1.0, t / 0.006) * std::exp(-t * 3.2) * std::min(1.0, (double)(count - i) / (rate * 0.012));
        double v = std::sin(2 * 3.14159265 * freq * t) + 0.35 * std::sin(4 * 3.14159265 * freq * t) + 0.12 * std::sin(6 * 3.14159265 * freq * t);

        pcm[(size_t)i] = (int16_t)std::clamp((int)(v * a * 5200 * level), -32767, 32767);
    }

    host.PlayPcm(pcm.data(), pcm.size(), rate);
}


void PcCoreGui::PlayWavSelected()
{
    Pane& p = panes[active];

    if (p.selected < 0 || p.selected >= (int)p.entries.size() || p.entries[p.selected].directory)
    {
        status = "Select a .WAV file in the File Manager";
        return;
    }

    PcVolume* volume = VolumeOf(p.drive);
    std::vector<uint8_t> data;

    if (!volume || !volume->ReadFile(FullPath(active, p.entries[p.selected].name), data) || data.size() < 44 ||
        std::memcmp(data.data(), "RIFF", 4) != 0 || std::memcmp(data.data() + 8, "WAVE", 4) != 0)
    {
        status = "Not a WAV file";
        return;
    }

    int channels = 0, rate = 0, bits = 0;
    const uint8_t* samples = nullptr;
    size_t bytes = 0;

    for (size_t at = 12; at + 8 <= data.size();)
    {
        uint32_t size = (uint32_t)data[at + 4] | ((uint32_t)data[at + 5] << 8) | ((uint32_t)data[at + 6] << 16) | ((uint32_t)data[at + 7] << 24);

        if (std::memcmp(data.data() + at, "fmt ", 4) == 0 && at + 24 <= data.size())
        {
            int format = data[at + 8] | (data[at + 9] << 8);

            if (format != 1 && format != 0xFFFE)
            {
                status = "Only PCM WAV files are supported";
                return;
            }

            channels = data[at + 10] | (data[at + 11] << 8);
            rate = (int)((uint32_t)data[at + 12] | ((uint32_t)data[at + 13] << 8) | ((uint32_t)data[at + 14] << 16));
            bits = data[at + 22] | (data[at + 23] << 8);
        }
        else if (std::memcmp(data.data() + at, "data", 4) == 0)
        {
            samples = data.data() + at + 8;
            bytes = std::min<size_t>(size, data.size() - at - 8);
        }

        at += 8 + size + (size & 1);
    }

    if (!samples || channels < 1 || rate < 4000 || (bits != 8 && bits != 16))
    {
        status = "Unsupported WAV format";
        return;
    }

    size_t frame = (size_t)channels * (bits / 8);
    std::vector<int16_t> mono(bytes / frame);

    for (size_t i = 0; i < mono.size(); i++)
    {
        int sum = 0;

        for (int c = 0; c < channels; c++)
        {
            const uint8_t* s = samples + i * frame + (size_t)c * (bits / 8);

            sum += bits == 8 ? ((int)s[0] - 128) << 8 : (int16_t)(s[0] | (s[1] << 8));
        }

        mono[i] = (int16_t)(sum / channels);
    }

    host.StopPcm();
    host.PlayPcm(mono.data(), mono.size(), rate);

    status = "Playing " + p.entries[p.selected].name + " (" + std::to_string(mono.size() / rate) + " s) via Intel HD Audio";
    dirty = true;
}
