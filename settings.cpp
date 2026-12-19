#include "ui.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <stdexcept>
#include <utility>

namespace {

constexpr ushort cmEarlier = 140;
constexpr ushort cmLater = 141;
constexpr ushort cmReset = 142;
constexpr ushort cmAddRule = 143;
constexpr ushort cmEditRule = 144;
constexpr ushort cmRemoveRule = 145;

constexpr std::array algorithmTitles{
    "Key exchange", "Host key", "Encryption", "Data integrity", "Compression"
};

class SettingsList : public TListViewer {
public:
    SettingsList(TRect bounds, TScrollBar *bar) : TListViewer(bounds, 1, nullptr, bar) {}

    void getText(char *dest, short item, short maxLen) override
    {
        const auto text = displayText(lines.at(item));
        std::snprintf(dest, static_cast<size_t>(maxLen) + 1, "%s", text.c_str());
    }

    void reset(std::vector<std::string> content, int index = 0)
    {
        lines = std::move(content);
        setRange(static_cast<short>(lines.size()));
        if (range)
            focusItem(std::clamp(index, 0, range - 1));
        drawView();
    }

private:
    std::vector<std::string> lines;
};

SettingsList *addList(TDialog &dialog, int top, int bottom)
{
    auto *bar = new TScrollBar(TRect(dialog.size.x - 3, top, dialog.size.x - 2, bottom));
    auto *list = new SettingsList(TRect(2, top, dialog.size.x - 3, bottom), bar);
    dialog.insert(bar);
    dialog.insert(list);
    return list;
}

class AlgorithmDialog : public TDialog {
public:
    AlgorithmDialog(AlgorithmGroup group, const std::vector<std::string> &saved) :
        TWindowInit(initFrame),
        TDialog(TRect(0, 0, 69, 19), algorithmTitles[static_cast<size_t>(group)])
    {
        options |= ofCentered;
        const auto available = availableAlgorithms(group);
        const auto supported = [&available](const auto &name) {
            return std::find(available.begin(), available.end(), name) != available.end();
        };
        for (const auto &name : saved)
            rows.push_back({name, true, supported(name)});
        for (const auto &name : available)
            if (std::find(saved.begin(), saved.end(), name) == saved.end())
                rows.push_back({name, false, true});
        list = addList(*this, 3, 15);
        insert(new TLabel(TRect(2, 1, 67, 2),
                          "Space toggles. Empty selection uses libssh defaults.", list));
        insert(new TButton(TRect(2, 16, 13, 18), "~U~p", cmEarlier, bfNormal));
        insert(new TButton(TRect(14, 16, 25, 18), "~D~own", cmLater, bfNormal));
        insert(new TButton(TRect(26, 16, 38, 18), "~R~eset", cmReset, bfNormal));
        addButtons(*this, "OK");
        refresh();
        list->select();
    }

    std::vector<std::string> selection() const
    {
        std::vector<std::string> active;
        for (const auto &row : rows)
            if (row.checked)
                active.push_back(row.name);
        return active;
    }

    Boolean valid(ushort command) override
    {
        if (command == cmOK &&
            std::any_of(rows.begin(), rows.end(), [](const Row &row) {
                return row.checked && !row.supported;
            })) {
            showError("Uncheck the algorithms unavailable in this libssh build.");
            return False;
        }
        return TDialog::valid(command);
    }

    void handleEvent(TEvent &event) override
    {
        if ((event.what == evKeyDown && current == list &&
             event.keyDown.charScan.charCode == ' ') ||
            (event.what == evBroadcast && event.message.command == cmListItemSelected &&
             event.message.infoPtr == list)) {
            if (list->range) {
                auto &row = rows[list->focused];
                if (row.supported || row.checked)
                    row.checked = !row.checked;
                refresh(list->focused);
            }
            clearEvent(event);
            return;
        }
        if (event.what == evCommand) {
            const int index = list->focused;
            const auto command = event.message.command;
            if (command == cmEarlier || command == cmLater) {
                const int next = index + (command == cmEarlier ? -1 : 1);
                if (next >= 0 && next < list->range) {
                    std::swap(rows[index], rows[next]);
                    refresh(next);
                }
                list->select();
                clearEvent(event);
                return;
            }
            if (command == cmReset) {
                for (auto &row : rows)
                    row.checked = false;
                refresh();
                list->select();
                clearEvent(event);
                return;
            }
        }
        TDialog::handleEvent(event);
    }

private:
    struct Row {
        std::string name;
        bool checked;
        bool supported;
    };

    SettingsList *list;
    std::vector<Row> rows;

    void refresh(int focus = 0)
    {
        std::vector<std::string> names;
        for (const auto &row : rows)
            names.push_back((row.checked ? "[x] " : "[ ] ") + row.name +
                            (row.supported ? "" : " (unavailable)"));
        list->reset(std::move(names), focus);
    }
};

int parsePort(const char *text)
{
    int port = 0;
    const auto *end = text + std::char_traits<char>::length(text);
    const auto result = std::from_chars(text, end, port);
    return result.ec == std::errc{} && result.ptr == end ? port : 0;
}

std::string endpoints(const ForwardRule &rule)
{
    const auto endpoint = [](const std::string &host, int port) {
        return (host.find(':') == host.npos ? host : "[" + host + "]") + ":" + std::to_string(port);
    };
    return std::string(rule.direction == ForwardDirection::clientToServer ? "C2S  " : "S2C  ") +
        endpoint(rule.listenHost, rule.listenPort) + " -> " + endpoint(rule.targetHost, rule.targetPort);
}

class SettingsCombo : public TButton {
public:
    SettingsCombo(TRect bounds, std::array<const char *, 2> names, size_t selected) :
        TButton(bounds, caption(names[selected]), cmValid, bfNormal), names(names), selected(selected)
    {}

    size_t value() const { return selected; }

    void press() override
    {
        constexpr ushort first = 147;
        constexpr ushort second = 148;
        auto &choices = *new TMenuItem(names[0], first, kbNoKey) +
                        *new TMenuItem(names[1], second, kbNoKey);
        const auto choice = popupMenu(makeGlobal(TPoint{0, size.y}), choices);
        if (choice == first || choice == second) {
            selected = choice == first ? 0 : 1;
            delete[] title;
            title = newStr(caption(names[selected]));
            drawView();
        }
    }

private:
    std::array<const char *, 2> names;
    size_t selected;

    static std::string caption(const char *name)
    {
        return std::string(name) + " ▾";
    }
};

class ProxyToggle : public TCheckBoxes {
public:
    ProxyToggle(bool enabled) :
        TCheckBoxes(TRect(2, 2, 24, 3), new TSItem("~U~se proxy", nullptr))
    {
        value = enabled;
    }

    void setFields(std::array<TView *, 5> fields)
    {
        this->fields = fields;
        refreshFields();
    }

    void press(int item) override
    {
        TCheckBoxes::press(item);
        refreshFields();
    }

private:
    std::array<TView *, 5> fields{};

    void refreshFields()
    {
        const auto enabled = mark(0);
        for (auto *field : fields) {
            if (enabled)
                field->options |= ofSelectable;
            else
                field->options &= ~ofSelectable;
            field->setState(sfDisabled, Boolean(!enabled));
            field->drawView();
        }
    }
};

class ForwardingDialog : public TDialog {
public:
    explicit ForwardingDialog(std::vector<ForwardRule> saved) :
        TWindowInit(initFrame), TDialog(TRect(0, 0, 74, 18), "Port forwardings"),
        rules(std::move(saved))
    {
        options |= ofCentered;
        list = addList(*this, 3, 14);
        insert(new TLabel(TRect(2, 1, 72, 2), "C2S: listens locally.  S2C: listens on the SSH server.", list));
        insert(new TButton(TRect(2, 15, 13, 17), "~N~ew", cmAddRule, bfNormal));
        insert(new TButton(TRect(14, 15, 25, 17), "~E~dit", cmEditRule, bfNormal));
        insert(new TButton(TRect(26, 15, 38, 17), "~R~emove", cmRemoveRule, bfNormal));
        addButtons(*this, "OK");
        refresh();
        list->select();
    }

    std::vector<ForwardRule> rules;

    void handleEvent(TEvent &event) override
    {
        if (event.what == evCommand) {
            const auto command = event.message.command;
            if (command == cmAddRule || command == cmEditRule || command == cmRemoveRule) {
                const bool add = command == cmAddRule;
                if (add || list->range) {
                    const auto index = add ? rules.size() : static_cast<size_t>(list->focused);
                    if (command == cmRemoveRule)
                        rules.erase(rules.begin() + index);
                    else
                        editRule(index);
                    refresh(index);
                    list->select();
                }
                clearEvent(event);
                return;
            }
        }
        TDialog::handleEvent(event);
    }

private:
    SettingsList *list;

    void refresh(int focus = 0)
    {
        std::vector<std::string> items;
        items.reserve(rules.size());
        for (const auto &rule : rules)
            items.push_back(endpoints(rule));
        list->reset(std::move(items), focus);
    }

    void editRule(size_t index)
    {
        const bool add = index == rules.size();
        const auto original = add ? ForwardRule{} : rules[index];
        auto dialog = makeDialog(65, 16, "Port forwarding rule");
        auto *direction = new SettingsCombo(TRect(16, 2, 39, 4), {"Server2client", "Client2server"},
                                            original.direction == ForwardDirection::serverToClient ? 0 : 1);
        dialog->insert(direction);
        dialog->insert(new TLabel(TRect(2, 2, 15, 3), "~D~irection", direction));
        auto *listenHost = addField(*dialog, 4, "~L~isten address", 255, original.listenHost);
        auto *listenPort = addField(*dialog, 6, "Listen ~p~ort", 5,
                                   original.listenPort ? std::to_string(original.listenPort) : "");
        auto *targetHost = addField(*dialog, 8, "~T~arget address", 255, original.targetHost);
        auto *targetPort = addField(*dialog, 10, "Ta~r~get port", 5,
                                   original.targetPort ? std::to_string(original.targetPort) : "");
        addButtons(*dialog, "OK");
        direction->select();
        while (TProgram::deskTop->execView(dialog.get()) == cmOK) {
            try {
                auto updated = rules;
                if (add)
                    updated.emplace_back();
                updated[index] = {
                    direction->value() == 0 ? ForwardDirection::serverToClient : ForwardDirection::clientToServer,
                    listenHost->data, parsePort(listenPort->data),
                    targetHost->data, parsePort(targetPort->data)
                };
                validateForwardings(updated);
                rules = std::move(updated);
                return;
            } catch (const std::exception &error) {
                showError(error.what());
            }
        }
    }
};

} // namespace

bool editProxy(ProxySettings &proxy)
{
    auto dialog = makeDialog(65, 17, "Proxy");
    auto *toggle = new ProxyToggle(proxy.enabled);
    dialog->insert(toggle);
    auto *type = new SettingsCombo(TRect(16, 4, 33, 6), {"HTTP", "SOCKS5"},
                                   proxy.type == ProxyType::http ? 0 : 1);
    dialog->insert(type);
    dialog->insert(new TLabel(TRect(2, 4, 15, 5), "Proxy ~t~ype", type));
    auto *server = addField(*dialog, 6, "~S~erver", 255, proxy.server);
    auto *port = addField(*dialog, 8, "P~o~rt", 5, proxy.port ? std::to_string(proxy.port) : "");
    auto *username = addField(*dialog, 10, "User~n~ame", 511, proxy.username);
    auto *password = addField(*dialog, 12, "~P~assword", 511, proxy.password, true);
    addButtons(*dialog, "OK");
    toggle->setFields({type, server, port, username, password});
    toggle->select();
    while (TProgram::deskTop->execView(dialog.get()) == cmOK) {
        try {
            const auto number = parsePort(port->data);
            if (*port->data && (number < 1 || number > 65535))
                throw std::runtime_error("Enter a proxy port from 1 to 65535.");
            ProxySettings edited{
                toggle->mark(0) != False, type->value() == 0 ? ProxyType::http : ProxyType::socks5,
                server->data, number, username->data, password->data
            };
            validateProxy(edited);
            proxy = std::move(edited);
            return true;
        } catch (const std::exception &error) {
            showError(error.what());
        }
    }
    return false;
}

void editAlgorithms(AlgorithmGroup group, std::vector<std::string> &selection)
{
    auto *dialog = new AlgorithmDialog(group, selection);
    const Dialog owner(dialog);
    if (TProgram::deskTop->execView(dialog) == cmOK)
        selection = dialog->selection();
}

bool editForwardings(std::vector<ForwardRule> &rules)
{
    auto *dialog = new ForwardingDialog(rules);
    const Dialog owner(dialog);
    if (TProgram::deskTop->execView(dialog) != cmOK)
        return false;
    rules = std::move(dialog->rules);
    return true;
}
