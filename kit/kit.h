#pragma once
// Process kits: everything OpenVLSI knows of a manufacturing process, as files anyone can write. A kit is a folder with a kit.json (docs/kits.md) and what
// that names. The ones that come with the app are no different from a company's own.
//
// Looked for in three places, the first that has a name wins: kits/ beside the workspace, the user's own (OPENVLSI_KITS, else ~/OpenVLSI/kits), and those
// built in. {"extends": "ihp-sg13g2"} starts from another kit: objects are merged key by key and tables row by row,
// a row found by its name (or its layer); {"name": "x", "remove": true} takes one out. Anything else is replaced.
#include <QJsonObject>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace kit {

struct Kit {
    std::string name;
    std::string where;               // "workspace", "yours" or "built in"
    std::vector<std::string> folders;  // its own, then those of the kits it extends; one built in is a resource (:/kits/...)
    QJsonObject json;                // merged with what it extends
    QJsonObject own;                 // its file's alone
    std::string error;               // why it cannot be read at all; "" when it can
};
using KitPtr = std::shared_ptr<const Kit>;

// Reads the folders again where something in them changed. workspace: the folder of the open workspace, "" none. Cheap: a few files' times.
// written: this program has just changed one, so read them whatever their times say
void refresh(const std::string& workspace, bool written = false);
std::vector<KitPtr> all();                   // by name
KitPtr find(const std::string& name);        // null: there is none
uint64_t generation();                       // grows when any kit does change
std::string userFolder();
KitPtr read(const std::string& folder);      // one folder, wherever it is: for checking a kit before it is put in place

// A file the kit names, from its own folder or, extended, from the one it extends. "" when none has it
std::string text(const Kit& k, const std::string& file);
std::string path(const Kit& k, const std::string& file);  // on disk: "" for one built in, or absent

// kit.json as a person reads it: in a set order, a row of a table on a line
std::string written(const QJsonObject& json);
// The kit's own file with one value changed: a path of names, a table's row by its name ({"layout", "metals", "Metal1", "min_width_um"}). null takes the value or
// the row out. Throws where the path leads nowhere
QJsonObject changed(const Kit& k, const std::vector<std::string>& path, const QJsonValue& value);

// Reading a kit's fields, collecting every problem with its place in the file ("layout.metals[2].min_width_um is missing") instead of stopping at one
class Reader {
public:
    Reader(const QJsonObject& o, std::string at, std::vector<std::string>* problems) : o_(o), at_(std::move(at)), problems_(problems) {}
    bool has(const char* key) const { return o_.contains(key); }
    double number(const char* key, double otherwise, double least = -1e300) const;  // a number of at least that; required(...) for one that must be there
    double required(const char* key, double least = -1e300) const;
    std::string text(const char* key, const std::string& otherwise = "") const;
    std::string requiredText(const char* key) const;
    bool flag(const char* key, bool otherwise = false) const;
    std::vector<std::string> texts(const char* key) const;
    Reader object(const char* key) const;                    // empty when it is not there
    std::vector<Reader> rows(const char* key) const;         // a list of objects
    void known(std::initializer_list<const char*> keys) const;  // anything else is a misspelling, said so
    void problem(const std::string& what) const;             // at this object
    void problem(const char* key, const std::string& what) const;
    const std::string& at() const { return at_; }
    const QJsonObject& json() const { return o_; }

private:
    std::string place(const char* key) const { return at_.empty() ? key : at_ + "." + key; }
    QJsonObject o_;
    std::string at_;
    std::vector<std::string>* problems_;
};

}  // namespace kit
