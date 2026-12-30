#include "persistence_stage_bench.h"

#include "mail_system/back/db/mysql_service.h"
#include "mail_system/back/db/sql_queries.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>

namespace {
using namespace stage_bench;
using mail_system::MySQLConnection;
namespace sql = mail_system::db::sql;
constexpr const char* kDomain = "stage.test";
namespace fs = std::filesystem;

std::string worktree_setting(const std::string& key) {
    std::ifstream env(".agent-env");
    const auto prefix = key + "=\"";
    for (std::string line; std::getline(env, line);) {
        if (line.compare(0, prefix.size(), prefix) != 0 || line.back() != '"') continue;
        const auto value = line.substr(prefix.size(), line.size() - prefix.size() - 1);
        const auto* exported = std::getenv(key.c_str());
        require(exported && value == exported && !value.empty(), "source the matching .agent-env first");
        return value;
    }
    throw std::runtime_error("missing worktree resource assignment: " + key);
}

struct DbConfig {
    std::string database, user, password;
    unsigned port;
    fs::path datadir;

    std::string schema(unsigned shard) const {
        return datadir.empty() ? database : database + (shard == 0 ? "_stage_a" : "_stage_b");
    }

    static DbConfig load_private(const fs::path& path) {
        require(fs::canonical(worktree_setting("AGENT_WORKTREE")) == fs::current_path() &&
                worktree_setting("AGENT_DB") == assigned_database(), "not the assigned bench worktree");
        const auto root = fs::canonical(worktree_setting("AGENT_TMP_ROOT"));
        const auto file = fs::canonical(path);
        const auto run = file.parent_path();
        require(run.parent_path() == root && run.filename().string().find("metadata-shards-") == 0 &&
                file.filename() == "bench.json" && fs::is_regular_file(file), "expected a private fixture configuration");
        const auto data = fs::canonical(run / "data");
        require(data.parent_path() == run && data.filename() == "data" && fs::is_directory(data), "expected a private datadir");
        std::ifstream in(file);
        const auto config = Json::parse(in, nullptr, false);
        const auto port = number(worktree_setting("AGENT_PORT_BASE"), 20000, 65436) + 94;
        require(config.is_object() && config.contains("port") && config["port"].is_number_unsigned() &&
                config["port"] == port && config.contains("password") && config["password"].is_string(),
                "invalid private fixture configuration");
        const auto password = config["password"].get<std::string>();
        require(std::regex_match(password, std::regex("[0-9a-f]{32}")), "invalid private fixture password");
        return {assigned_database(), "metadata_stage", password, port, data};
    }

    static DbConfig load() {
        require(std::filesystem::is_regular_file(".agent-env"), "run from the isolated agent worktree");
        const auto database = assigned_database();
        std::ifstream in("config/db_config.json");
        require(bool(in), "missing worktree database configuration");
        const auto config = Json::parse(in);
        const auto host = config.at("host").get<std::string>();
        const int port = config.at("port").get<int>();
        require((host == "localhost" || host == "127.0.0.1") && config.at("database") == database &&
                config.at("achieve") == "mysql" && config.value("nodes", Json::array()).empty() &&
                port > 0 && port <= 65535, "expected one local MySQL database assigned to this worktree");
        return {database, config.at("user"), config.at("password"), static_cast<unsigned>(port), {}};
    }
    std::unique_ptr<MySQLConnection> connect(unsigned shard = 0) const {
        auto conn = std::make_unique<MySQLConnection>();
        const auto database = schema(shard);
        conn->set_connection_params("127.0.0.1", user, password, database, port);
        require(conn->connect(), "cannot connect to isolated MySQL fixture");
        const auto selected = conn->query(datadir.empty() ? "SELECT DATABASE() AS selected" :
            "SELECT DATABASE() AS selected, @@port AS port, @@datadir AS datadir");
        require(selected && selected->get_row_count() == 1 && selected->get_value(0, "selected") == database,
                "MySQL did not select the isolated database");
        if (!datadir.empty()) {
            require(selected->get_value(0, "port") == std::to_string(port) &&
                    fs::canonical(selected->get_value(0, "datadir")) == datadir,
                    "MySQL private instance identity mismatch");
        }
        return conn;
    }
};

[[noreturn]] void db_error(MySQLConnection& conn, const char* stage) {
    const auto error = conn.last_error_snapshot();
    throw std::runtime_error(std::string(stage) + (error ? " native errno=" + std::to_string(error->native_code) : ""));
}

void exec(MySQLConnection& conn, const std::string& statement, const char* stage = "SQL execution failed") {
    if (!conn.execute(statement)) db_error(conn, stage);
}

std::shared_ptr<pr::IDBResult> query(MySQLConnection& conn, const std::string& statement) {
    auto result = conn.query(statement);
    if (!result) db_error(conn, "fixture query failed");
    return result;
}

std::string join(const std::vector<std::string>& values) {
    std::string out;
    for (const auto& value : values) {
        if (!out.empty()) out += ',';
        out += value;
    }
    return out;
}

void transaction(MySQLConnection& conn, const std::vector<mail>& messages, unsigned offset, unsigned step,
                 unsigned count, bool multi, bool publish = true, std::vector<double>* inbox_samples = nullptr) {
    if (!conn.begin_transaction()) db_error(conn, "BEGIN failed");
    static const std::string domain = kDomain;
    const auto insert_inbox = [&](const std::string& statement) {
        const auto before = inbox_samples ? Clock::now() : Tick{};
        exec(conn, statement, "INBOX insert failed");
        if (inbox_samples) inbox_samples->push_back(ms(before, Clock::now()));
    };
    try {
        if (multi) {
            const std::vector<std::string> domains{domain};
            std::vector<sql::SmtpBatchMail> rows;
            rows.reserve(count);
            for (unsigned i = 0; i < count; ++i) rows.push_back({messages[offset + i * step], domains});
            exec(conn, sql::build_insert_batch_mails(rows, &conn), "mail insert failed");
            exec(conn, sql::build_insert_batch_recipients(rows, &conn), "recipient insert failed");
            insert_inbox(sql::build_insert_batch_inboxes(rows, &conn));
        } else {
            for (unsigned i = 0; i < count; ++i) {
                const auto& m = messages[offset + i * step];
                exec(conn, sql::build_insert_mail(m.id, m.subject, m.body_path, m.send_time, &conn), "mail insert failed");
                exec(conn, sql::build_insert_recipients(m, std::vector<std::string>{domain}, &conn), "recipient insert failed");
                insert_inbox(sql::build_insert_mailbox_for_recipient(m.id, m.to.front(), &conn));
            }
        }
    } catch (...) {
        if (!conn.rollback()) conn.disconnect();
        throw;
    }
    if (publish ? !conn.commit() : !conn.rollback()) {
        const auto error = conn.last_error_snapshot();
        conn.disconnect();
        throw std::runtime_error(std::string(publish ? "COMMIT outcome uncertain" : "smoke ROLLBACK failed") +
                                 (error ? " native errno=" + std::to_string(error->native_code) : ""));
    }
}

struct Fixture {
    struct Inbox { std::string address, box, user, epoch; };
    const std::uint64_t base;
    const std::string tag, sender;
    const unsigned count;
    const bool split;
    std::vector<Inbox> inboxes;
    std::vector<mail> messages;
    std::array<std::string, 2> addresses;
    std::string ids;
    std::array<bool, 2> accounts_created{};

    Fixture(unsigned n, unsigned boxes, bool split)
        : base(((std::uint64_t(std::random_device{}()) << 32 | std::random_device{}()) & ((1ULL << 45) - 1)) << 14),
          tag("metadata-stage-" + std::to_string(base)), sender(tag + "-s@" + kDomain), count(n), split(split) {
        require(base != 0, "invalid fixture nonce");
        std::array<std::vector<std::string>, 2> values;
        std::vector<std::string> numbers;
        for (unsigned i = 0; i < boxes; ++i) {
            inboxes.push_back({tag + "-r" + std::to_string(i) + '@' + kDomain, {}, {}, {}});
            values[writer_shard(i)].push_back("'" + inboxes.back().address + "'");
        }
        for (unsigned s = 0; s < addresses.size(); ++s) addresses[s] = join(values[s]);
        for (unsigned i = 0; i < n + boxes + (split ? 2 : 1); ++i) { // warmup and rollback probes
            const auto id = base + (i ^ 1U) + 1; // nonmonotone: UID order must not follow numeric mail ID
            mail m{};
            m.id = id;
            m.ids = {id + 8192};
            m.from = sender;
            m.to = {inboxes[i % boxes].address};
            m.subject = "stage body metadata";
            m.body_path = tag; // Never a real file. Also used as an ownership marker.
            m.send_time = 1735689600;
            numbers.push_back(std::to_string(id));
            messages.push_back(std::move(m));
        }
        ids = join(numbers);
    }

    // 64 INBOXes and four striped writers: each INBOX stays on one writer
    // in both arms. Only the mapping of those writers to schemas changes.
    unsigned writer_shard(unsigned writer) const { return split ? writer % 2 : 0; }
    unsigned mail_shard(unsigned index) const { return writer_shard(index % inboxes.size()); }

    void provision(MySQLConnection& admin, unsigned shard) {
        require(query(admin, "SELECT 1 FROM mails WHERE id IN (" + ids + ")")->get_row_count() == 0,
                "fixture mail IDs already exist");
        const auto& cohort = addresses[shard];
        if (cohort.empty()) return;
        require(query(admin, "SELECT 1 FROM users WHERE mail_address IN (" + cohort + ")")->get_row_count() == 0,
                "fixture users already exist");
        std::vector<std::string> values;
        for (unsigned i = 0; i < inboxes.size(); ++i)
            if (writer_shard(i) == shard) values.push_back("('" + inboxes[i].address + "','!','" + tag + "')");
        accounts_created[shard] = true; // The INSERT acknowledgement itself may be lost.
        exec(admin, "INSERT INTO users (mail_address,password,name) VALUES " + join(values));
        const auto state = query(admin, "SELECT u.mail_address AS address,u.id AS user_id,b.id AS box_id,"
            "s.uidvalidity AS epoch,s.uidnext AS uidnext FROM users u JOIN mailboxes b ON b.user_id=u.id AND b.box_type=1 "
            "JOIN imap_mailbox_state s ON s.mailbox_id=b.id WHERE u.mail_address IN (" + cohort + ")")->get_all_rows();
        require(state.size() == values.size(), "expected one real trigger-created INBOX per fixture user");
        for (const auto& row : state) {
            auto it = std::find_if(inboxes.begin(), inboxes.end(), [&](const auto& b) { return b.address == row.at("address"); });
            require(it != inboxes.end() && it->box.empty() && row.at("uidnext") == "1", "unexpected initial UID state");
            it->box = row.at("box_id");
            it->user = row.at("user_id");
            it->epoch = row.at("epoch");
        }
    }

    void cleanup(MySQLConnection& admin, unsigned shard) {
        if (!accounts_created[shard]) return;
        const auto& cohort = addresses[shard];
        if (!admin.begin_transaction()) db_error(admin, "fixture cleanup BEGIN failed");
        try {
            exec(admin, "DELETE FROM mails WHERE body_path='" + tag + "' AND id IN (" + ids + ")");
            exec(admin, "DELETE FROM users WHERE name='" + tag + "' AND mail_address IN (" + cohort + ")");
        } catch (...) {
            if (!admin.rollback()) admin.disconnect();
            throw;
        }
        if (!admin.commit()) { admin.disconnect(); throw std::runtime_error("fixture cleanup COMMIT uncertain"); }
        require(query(admin, "SELECT 1 FROM users WHERE mail_address IN (" + cohort + ")")->get_row_count() == 0 &&
                query(admin, "SELECT 1 FROM mails WHERE body_path='" + tag + "' AND id IN (" + ids + ")")->get_row_count() == 0,
                "fixture cleanup did not reconcile");
        accounts_created[shard] = false;
    }

    unsigned verify(MySQLConnection& admin, unsigned writers, unsigned shard) const {
        const auto rows = query(admin, "SELECT m.id AS mail_id,r.id AS recipient_id,r.recipient,r.sender,r.status,"
            "m.subject,l.mailbox_id,l.user_id,q.uid,s.uidvalidity,s.uidnext FROM mails m "
            "JOIN mail_recipients r ON r.mail_id=m.id JOIN mail_mailbox l ON l.mail_id=m.id "
            "JOIN imap_mailbox_uid q ON q.mailbox_id=l.mailbox_id AND q.mail_mailbox_id=l.id "
            "JOIN imap_mailbox_state s ON s.mailbox_id=l.mailbox_id "
            "WHERE m.body_path='" + tag + "' AND m.id IN (" + ids + ")")->get_all_rows();
        const auto expected = count + inboxes.size();
        std::map<std::string, unsigned> index;
        unsigned verified = 0;
        for (unsigned i = 0; i < expected; ++i) {
            if (mail_shard(i) != shard) continue;
            index.emplace(std::to_string(messages[i].id), i);
            if (i >= inboxes.size()) ++verified;
        }
        require(rows.size() == index.size(), "metadata/inbox/UID row counts differ from confirmed transactions");
        require(query(admin, "SELECT id FROM mails WHERE id IN (" + ids + ")")->get_row_count() == index.size(),
                "unexpected mail ID in schema");
        require(query(admin, "SELECT o.id FROM mail_outbox o WHERE o.mail_id IN (" + ids + ")")->get_row_count() == 0,
                "metadata benchmark created outbox rows");
        std::vector<std::set<unsigned>> uids(inboxes.size());
        for (const auto& row : rows) {
            const auto at = index.find(row.at("mail_id"));
            require(at != index.end(), "mail ID repeated or published in the wrong schema");
            const auto i = at->second;
            const auto& m = messages[i];
            const auto& box = inboxes[i % inboxes.size()];
            const auto uid = number(row.at("uid"), 1, static_cast<unsigned>(expected));
            const auto ordinal = i / inboxes.size() + 1;
            const auto end = 1 + expected / inboxes.size() + (i % inboxes.size() < expected % inboxes.size());
            require(row.at("recipient_id") == std::to_string(m.ids.front()) && row.at("sender") == sender &&
                    row.at("recipient") == box.address && row.at("subject") == m.subject &&
                    row.at("status") == "1" && row.at("mailbox_id") == box.box && row.at("user_id") == box.user &&
                    row.at("uidvalidity") == box.epoch && number(row.at("uidnext"), 2, expected + 1) == end &&
                    uid < end && ((inboxes.size() % writers != 0) || uid == ordinal) &&
                    uids[i % inboxes.size()].insert(uid).second, "mail identity, recipient or UID sequence mismatch");
            index.erase(at);
        }
        require(index.empty(), "not all timed/warmup IDs were recovered");
        return verified;
    }
};

struct Timings {
    std::vector<double> tx, inbox, wait, total;
    unsigned attempts = 0, commits = 0, writes = 0;
    Tick last{};
};

struct RowLockStatus {
    std::uint64_t waits, ms;
};

RowLockStatus row_lock_status(MySQLConnection& conn) {
    const auto rows = query(conn, "SHOW GLOBAL STATUS WHERE Variable_name IN "
                                 "('Innodb_row_lock_waits', 'Innodb_row_lock_time')")->get_all_rows();
    std::map<std::string, std::uint64_t> counters;
    for (const auto& row : rows) counters.emplace(row.at("Variable_name"), std::stoull(row.at("Value")));
    return {counters.at("Innodb_row_lock_waits"), counters.at("Innodb_row_lock_time")};
}

Json measure(const DbConfig& config, const Fixture& fixture, unsigned writers, unsigned batch, bool multi, unsigned rate,
             MySQLConnection* monitor) {
    std::promise<Arrivals> begin;
    const auto starting = begin.get_future().share();
    std::vector<std::promise<void>> ready(writers);
    std::vector<std::future<void>> initialized;
    for (auto& r : ready) initialized.push_back(r.get_future());
    std::vector<std::exception_ptr> errors(writers);
    std::vector<Timings> results(writers);
    std::vector<std::thread> threads;
    threads.reserve(writers);
    const auto warm = static_cast<unsigned>(fixture.inboxes.size());
    RowLockStatus before{};
    try {
        for (unsigned w = 0; w < writers; ++w) threads.emplace_back([&, w] {
            bool announced = false;
            try {
                auto conn = config.connect(fixture.writer_shard(w));
                ready[w].set_value();
                announced = true;
                const auto arrivals = starting.get();
                auto& out = results[w];
                for (unsigned i = w; i < fixture.count;) {
                    const auto n = arrivals.group(i, std::min(batch, (fixture.count - i + writers - 1) / writers));
                    const auto admitted = Clock::now();
                    ++out.attempts;
                    transaction(*conn, fixture.messages, warm + i, writers, n, multi, true,
                                monitor ? &out.inbox : nullptr);
                    out.last = Clock::now();
                    ++out.commits;
                    out.writes += multi ? 3 : 3 * n;
                    out.tx.push_back(ms(admitted, out.last));
                    for (unsigned j = 0; j < n; ++j) {
                        const auto scheduled = rate ? arrivals.due(i + j) : admitted;
                        out.wait.push_back(ms(scheduled, admitted));
                        out.total.push_back(ms(scheduled, out.last));
                    }
                    i += n * writers;
                }
            } catch (...) {
                errors[w] = std::current_exception();
                if (!announced) ready[w].set_exception(errors[w]);
            }
        });
        for (auto& r : initialized) r.get();
        if (monitor) before = row_lock_status(*monitor);
    } catch (...) {
        begin.set_exception(std::current_exception());
        for (auto& t : threads) t.join();
        throw;
    }
    const auto start = Clock::now();
    begin.set_value({start, rate});
    for (auto& t : threads) t.join();
    Json lock_stats;
    if (monitor) {
        const auto after = row_lock_status(*monitor);
        require(after.waits >= before.waits && after.ms >= before.ms, "MySQL row-lock counters reset");
        lock_stats = {{"row_lock_waits", after.waits - before.waits}, {"row_lock_ms", after.ms - before.ms}};
    }
    Timings merged;
    Json schema_counts = Json::array({{{"writers", 0}, {"messages", 0}, {"commits", 0}, {"dml", 0}},
                                      {{"writers", 0}, {"messages", 0}, {"commits", 0}, {"dml", 0}}});
    bool failed = false;
    for (unsigned w = 0; w < writers; ++w) {
        auto& out = results[w];
        merged.attempts += out.attempts;
        merged.commits += out.commits;
        merged.writes += out.writes;
        merged.last = std::max(merged.last, out.last);
        merged.tx.insert(merged.tx.end(), out.tx.begin(), out.tx.end());
        merged.inbox.insert(merged.inbox.end(), out.inbox.begin(), out.inbox.end());
        merged.wait.insert(merged.wait.end(), out.wait.begin(), out.wait.end());
        merged.total.insert(merged.total.end(), out.total.begin(), out.total.end());
        auto& stats = schema_counts[fixture.writer_shard(w)];
        stats["writers"] = stats["writers"].get<unsigned>() + 1;
        stats["messages"] = stats["messages"].get<unsigned>() + out.total.size();
        stats["commits"] = stats["commits"].get<unsigned>() + out.commits;
        stats["dml"] = stats["dml"].get<unsigned>() + out.writes;
        if (!errors[w]) continue;
        failed = true;
        try { std::rethrow_exception(errors[w]); }
        catch (const std::exception& e) { std::cerr << "writer " << w << ": " << e.what() << '\n'; }
        catch (...) { std::cerr << "writer " << w << ": unknown exception\n"; }
    }
    if (failed) {
        if (monitor) std::cerr << "SMTP_METADATA_FAILED " << Json{{"lock", lock_stats},
            {"attempted_transactions", merged.attempts}, {"confirmed_commits", merged.commits}}.dump() << '\n';
        throw std::runtime_error("metadata cell invalid; no verified throughput");
    }
    require(merged.total.size() == fixture.count && merged.commits > 0 &&
            merged.writes == 3 * (multi ? merged.commits : fixture.count), "transaction counters did not reconcile");
    const auto elapsed = ms(start, merged.last) / 1000.0;
    Json result = {{"mode", multi ? "multi" : "rowwise"}, {"inboxes", warm}, {"writers", writers},
            {"messages", fixture.count}, {"batch_limit", batch}, {"offered_rate", rate}, {"elapsed_s", elapsed},
            {"commits", merged.commits}, {"dml", merged.writes}, {"messages_per_s", fixture.count / elapsed},
            {"messages_per_commit", double(fixture.count) / merged.commits},
            {"transaction", percentiles(std::move(merged.tx))}, {"scheduled_wait", percentiles(std::move(merged.wait))},
            {"arrival_to_commit", percentiles(std::move(merged.total))}};
    if (monitor) {
        require(merged.inbox.size() == merged.commits, "expected one measured INBOX statement per transaction");
        result["inbox_statement"] = percentiles(std::move(merged.inbox));
        result["lock"] = std::move(lock_stats);
        result["schemas"] = std::move(schema_counts);
    }
    return result;
}
} // namespace

int main(int argc, char** argv) try {
    const bool disposable = argc == 6 && std::string_view(argv[1]) == "--loopback-disposable";
    if (!disposable && (argc != 8 || std::string_view(argv[1]) != "--loopback-worktree"))
        throw std::runtime_error("usage: smtp_metadata_stage_bench --loopback-worktree rowwise|multi hot|spread count batch writers rate(0=pre-fed)\n"
                                 "       smtp_metadata_stage_bench --loopback-disposable bench.json 1|2 hot|spread count");
    const std::string_view mode = disposable ? "rowwise" : argv[2], shape = argv[disposable ? 4 : 3];
    require((mode == "rowwise" || mode == "multi") && (shape == "hot" || shape == "spread"), "invalid metadata mode");
    const auto count = number(argv[disposable ? 5 : 4], 1, 4096);
    const auto batch = disposable ? 1U : number(argv[5], 1, 16);
    const auto writers = disposable ? 4U : number(argv[6], 1, 4), rate = disposable ? 0U : number(argv[7], 0, 100'000);
    const auto target = disposable ? number(argv[3], 1, 2) : 1U;
    require((writers == 1 || (writers == 4 && batch == 1 && !rate && mode == "rowwise" && count >= writers)) &&
            (rate == 0 || rate >= 100), "only the pre-fed rowwise B=1 control supports four writers");
    const auto config = disposable ? DbConfig::load_private(argv[2]) : DbConfig::load();
    const unsigned schemas = disposable ? 2 : 1; // Always verify the unused schema is empty of fixture IDs.
    std::array<std::unique_ptr<MySQLConnection>, 2> admin;
    for (unsigned s = 0; s < schemas; ++s) admin[s] = config.connect(s);
    Fixture fixture(count, shape == "hot" ? 1 : 64, target == 2 && shape == "spread");
    try {
        for (unsigned s = 0; s < schemas; ++s) fixture.provision(*admin[s], s);
        const auto warm = static_cast<unsigned>(fixture.inboxes.size());
        for (unsigned i = 0; i < warm; ++i)
            transaction(*admin[fixture.mail_shard(i)], fixture.messages, i, 1, 1, false);
        auto result = measure(config, fixture, writers, batch, mode == "multi", rate, disposable ? admin[0].get() : nullptr);
        if (count <= 128) { // Keep one rollback probe per active schema outside the measured stream.
            for (unsigned i = count + warm; i < fixture.messages.size(); ++i)
                transaction(*admin[fixture.mail_shard(i)], fixture.messages, i, 1, 1, mode == "multi", false);
        }
        unsigned verified = 0;
        for (unsigned s = 0; s < schemas; ++s) {
            const auto local = fixture.verify(*admin[s], writers, s);
            verified += local;
            if (disposable) {
                auto& stats = result["schemas"][s];
                require(stats["messages"] == local && stats["commits"] == local && stats["dml"] == 3 * local,
                        "per-schema operation counts did not reconcile");
                stats["verified"] = local;
            }
        }
        require(verified == count, "verified mail count did not reconcile");
        result["verified"] = verified;
        if (disposable) {
            result["schema_target"] = target;
            result["rollback_probes"] = count <= 128 ? fixture.messages.size() - count - warm : 0;
        }
        for (unsigned s = 0; s < schemas; ++s) fixture.cleanup(*admin[s], s);
        std::cout << "SMTP_METADATA_STAGE " << result.dump() << '\n';
    } catch (...) {
        for (unsigned s = 0; s < schemas; ++s) {
            try { if (fixture.accounts_created[s]) fixture.cleanup(*config.connect(s), s); }
            catch (...) { std::cerr << "owned fixture cleanup failed: " << fixture.tag << " schema " << s << '\n'; }
        }
        throw;
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "smtp_metadata_stage_bench: " << e.what() << '\n';
    return 1;
}
