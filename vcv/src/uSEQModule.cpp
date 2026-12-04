// uSEQ VCV Rack module — step 1: a WebSocket endpoint for the uSEQ editor.
//
// The editor (useq-perform, opened with `?nativeBridge`) connects to
// ws://127.0.0.1:17890 and talks the same JSON wire protocol it uses over
// USB serial: newline-terminated JSON requests, each carrying a requestId.
// This module prints every line it receives (panel + Rack log) and answers
// each request with a minimal success response so the editor's handshake,
// heartbeat and eval calls complete. No ModuLisp evaluation happens yet.

#include "plugin.hpp"
#include "WsServer.hpp"

#include <deque>
#include <mutex>

static const int kDefaultPort = 17890;
static const size_t kMaxLines = 64;
static const char* kReportedFirmware = "1.2.0";

struct USeqModule : Module
{
    WsServer server;
    int port = kDefaultPort;

    std::mutex linesMutex;
    std::deque<std::string> lines;
    std::string status;

    USeqModule()
    {
        config(0, 0, 0, 0);

        server.setOnOpen([this](int id, const std::string& origin) {
            INFO("uSEQ: editor connected (client %d, origin '%s')", id,
                 origin.c_str());
            addLine("-- connected" + (origin.empty() ? "" : " from " + origin));
        });
        server.setOnClose([this](int id, const std::string&) {
            INFO("uSEQ: editor disconnected (client %d)", id);
            addLine("-- disconnected");
        });
        server.setOnMessage([this](int id, const std::string& payload, bool) {
            onMessage(id, payload);
        });
        startServer();
    }

    ~USeqModule() override { server.stop(); }

    void startServer()
    {
        if (server.start(port))
        {
            INFO("uSEQ: listening on ws://127.0.0.1:%d", port);
            setStatus("ws://127.0.0.1:" + std::to_string(port));
        }
        else
        {
            WARN("uSEQ: could not listen: %s", server.getLastError().c_str());
            setStatus(server.getLastError());
        }
    }

    // ── server thread ────────────────────────────────────────────────

    void onMessage(int clientId, const std::string& payload)
    {
        // A WS message may hold several newline-terminated requests, or a
        // request may (in principle) span messages; the editor sends one
        // request per message in practice, so split on '\n' and treat each
        // non-empty piece as a line.
        size_t start = 0;
        while (start <= payload.size())
        {
            size_t nl = payload.find('\n', start);
            std::string line = payload.substr(
                start, nl == std::string::npos ? std::string::npos : nl - start);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (!line.empty())
                handleLine(clientId, line);
            if (nl == std::string::npos)
                break;
            start = nl + 1;
        }
    }

    void handleLine(int clientId, const std::string& line)
    {
        INFO("uSEQ rx: %s", line.c_str());

        json_error_t err;
        json_t* req = line[0] == '{' ? json_loads(line.c_str(), 0, &err) : nullptr;
        if (!req || !json_is_object(req))
        {
            // Plain text, e.g. the editor's legacy-firmware probe. Show it
            // and stay silent so the editor falls through to JSON hello.
            addLine(line);
            if (req)
                json_decref(req);
            return;
        }

        const char* type = json_string_value(json_object_get(req, "type"));
        const char* requestId = json_string_value(json_object_get(req, "requestId"));
        std::string t = type ? type : "?";

        if (t == "eval")
        {
            const char* code = json_string_value(json_object_get(req, "code"));
            addLine(std::string("> ") + (code ? code : ""));
        }
        else if (t != "ping") // heartbeats every few seconds would flood the panel
        {
            addLine("[" + t + "]");
        }

        if (requestId)
        {
            json_t* resp = json_object();
            json_object_set_new(resp, "type", json_string("response"));
            json_object_set_new(resp, "requestId", json_string(requestId));
            json_object_set_new(resp, "success", json_true());
            if (t == "hello")
            {
                json_object_set_new(resp, "mode", json_string("json"));
                json_object_set_new(resp, "fw", json_string(kReportedFirmware));
                json_object_set_new(resp, "protocol", json_integer(1));
            }
            char* s = json_dumps(resp, JSON_COMPACT);
            server.send(clientId, std::string(s) + "\n");
            free(s);
            json_decref(resp);
        }
        json_decref(req);
    }

    // ── shared state (server thread writes, UI thread reads) ─────────

    void addLine(const std::string& s)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        lines.push_back(s);
        while (lines.size() > kMaxLines)
            lines.pop_front();
    }

    void setStatus(const std::string& s)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        status = s;
    }

    void snapshot(std::vector<std::string>& outLines, std::string& outStatus)
    {
        std::lock_guard<std::mutex> lock(linesMutex);
        outLines.assign(lines.begin(), lines.end());
        outStatus = status;
    }

    // ── persistence ──────────────────────────────────────────────────

    json_t* dataToJson() override
    {
        json_t* root = json_object();
        json_object_set_new(root, "port", json_integer(port));
        return root;
    }

    void dataFromJson(json_t* root) override
    {
        json_t* p = json_object_get(root, "port");
        if (p && json_integer_value(p) > 0 && json_integer_value(p) != port)
        {
            port = (int)json_integer_value(p);
            startServer();
        }
    }
};

// Dark text area showing the status line and the most recent messages.
struct MessageDisplay : LedDisplay
{
    USeqModule* module = nullptr;

    void drawLayer(const DrawArgs& args, int layer) override
    {
        if (layer == 1)
        {
            std::shared_ptr<window::Font> font =
                APP->window->loadFont(asset::system("res/fonts/ShareTechMono-Regular.ttf"));
            if (!font)
                return;

            std::vector<std::string> lines;
            std::string status = "ws://127.0.0.1:17890";
            if (module)
                module->snapshot(lines, status);
            else
                lines = {"> (d1 (sqr bar))", "> (a1 (sin beat))"};

            const float pad = 4.f;
            const float lineH = 10.f;
            const float charW = 5.6f; // ShareTechMono at 10px, approximately
            size_t maxChars = (size_t)std::max(1.f, (box.size.x - 2 * pad) / charW);

            nvgFontFaceId(args.vg, font->handle);
            nvgFontSize(args.vg, 10.f);
            nvgTextAlign(args.vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
            nvgScissor(args.vg, 0, 0, box.size.x, box.size.y);

            // Status line
            nvgFillColor(args.vg, nvgRGB(0x80, 0xc0, 0xff));
            nvgText(args.vg, pad, pad, status.substr(0, maxChars).c_str(), nullptr);

            // Messages, wrapped to the box width, newest at the bottom.
            std::vector<std::string> rows;
            for (const auto& l : lines)
                for (size_t i = 0; i < l.size(); i += maxChars)
                    rows.push_back(l.substr(i, maxChars));

            size_t fit = (size_t)std::max(0.f, (box.size.y - 2 * pad - lineH - 4) / lineH);
            size_t first = rows.size() > fit ? rows.size() - fit : 0;
            nvgFillColor(args.vg, nvgRGB(0xd0, 0xff, 0xd0));
            float y = pad + lineH + 4;
            for (size_t i = first; i < rows.size(); i++, y += lineH)
                nvgText(args.vg, pad, y, rows[i].c_str(), nullptr);

            nvgResetScissor(args.vg);
        }
        LedDisplay::drawLayer(args, layer);
    }
};

struct USeqWidget : ModuleWidget
{
    USeqWidget(USeqModule* module)
    {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "res/uSEQ.svg")));

        addChild(createWidget<ScrewSilver>(Vec(RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewSilver>(Vec(box.size.x - 2 * RACK_GRID_WIDTH, 0)));
        addChild(createWidget<ScrewSilver>(Vec(RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));
        addChild(createWidget<ScrewSilver>(
            Vec(box.size.x - 2 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT - RACK_GRID_WIDTH)));

        MessageDisplay* display = createWidget<MessageDisplay>(mm2px(Vec(3.0, 14.0)));
        display->box.size = mm2px(Vec(75.28, 105.0));
        display->module = module;
        addChild(display);
    }
};

Model* modelUSeq = createModel<USeqModule, USeqWidget>("uSEQ");
