#include "persistence_stage_bench.h"

#include "mail_system/back/db/mysql_service.h"
#include "mail_system/back/db/sql_queries.h"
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

struct DbConfig {
    std::string database, user, password;
    unsigned port;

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
        return {database, config.at("user"), config.at("password"), static_cast<unsigned>(port)};
    }
    std::unique_ptr<MySQLConnection> connect() const {
        auto conn = std::make_unique<MySQLConnection>();
        conn->set_connection_params("127.0.0.1", user, password, database, port);
        require(conn->connect(), "cannot connect to isolated MySQL fixture");
        const auto selected = conn->query("SELECT DATABASE() AS selected");
        require(selected && selected->get_row_count() == 1 && selected->get_value(0, "selected") == database,
                "MySQL did not select the isolated database");
        return conn;
    }
};

[[noreturn]] void db_error(MySQLConnection& conn, const char* stage) {
    const auto error = conn.last_error_snapshot();
    throw std::runtime_error(std::string(stage) + (error ? " native errno=" + std::to_string(error->native_code) : ""));
}

void exec(MySQLConnection& conn, const std::string& statement) {
    if (!conn.execute(statement)) db_error(conn, "SQL execution failed");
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
                 unsigned count, bool multi, bool publish = true) {
    if (!conn.begin_transaction()) db_error(conn, "BEGIN failed");
    static const std::string domain = kDomain;
    try {
        if (multi) {
            std::vector<sql::SmtpBatchMail> rows;
            rows.reserve(count);
            for (unsigned i = 0; i < count; ++i) rows.push_back({messages[offset + i * step], domain});
            exec(conn, sql::build_insert_batch_mails(rows, &conn));
            exec(conn, sql::build_insert_batch_recipients(rows, &conn));
            exec(conn, sql::build_insert_batch_inboxes(rows, &conn));
        } else {
            for (unsigned i = 0; i < count; ++i) {
                const auto& m = messages[offset + i * step];
                exec(conn, sql::build_insert_mail(m.id, m.subject, m.body_path, m.send_time, &conn));
                exec(conn, sql::build_insert_recipients(m, domain, &conn));
                exec(conn, sql::build_insert_mailbox_for_recipient(m.id, m.to.front(), &conn));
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
    std::vector<Inbox> inboxes;
    std::vector<mail> messages;
    std::string addresses, ids;
    bool accounts_created = false;

    Fixture(unsigned n, unsigned boxes)
        : base(((std::uint64_t(std::random_device{}()) << 32 | std::random_device{}()) & ((1ULL << 45) - 1)) << 14),
          tag("metadata-stage-" + std::to_string(base)), sender(tag + "-s@" + kDomain), count(n) {
        require(base != 0, "invalid fixture nonce");
        std::vector<std::string> values, numbers;
        for (unsigned i = 0; i < boxes; ++i) {
            inboxes.push_back({tag + "-r" + std::to_string(i) + '@' + kDomain, {}, {}, {}});
            values.push_back("'" + inboxes.back().address + "'");
        }
        addresses = join(values);
        for (unsigned i = 0; i <= n + boxes; ++i) { // warmup plus one optional rollback probe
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

    void provision(MySQLConnection& admin) {
        require(query(admin, "SELECT 1 FROM users WHERE mail_address IN (" + addresses + ")")->get_row_count() == 0,
                "fixture users already exist");
        require(query(admin, "SELECT 1 FROM mails WHERE id IN (" + ids + ")")->get_row_count() == 0,
                "fixture mail IDs already exist");
        std::vector<std::string> values;
        for (const auto& inbox : inboxes) values.push_back("('" + inbox.address + "','!','" + tag + "')");
        accounts_created = true; // The INSERT acknowledgement itself may be lost.
        exec(admin, "INSERT INTO users (mail_address,password,name) VALUES " + join(values));
        const auto state = query(admin, "SELECT u.mail_address AS address,u.id AS user_id,b.id AS box_id,"
            "s.uidvalidity AS epoch,s.uidnext AS uidnext FROM users u JOIN mailboxes b ON b.user_id=u.id AND b.box_type=1 "
            "JOIN imap_mailbox_state s ON s.mailbox_id=b.id WHERE u.mail_address IN (" + addresses + ")")->get_all_rows();
        require(state.size() == inboxes.size(), "expected one real trigger-created INBOX per fixture user");
        for (const auto& row : state) {
            auto it = std::find_if(inboxes.begin(), inboxes.end(), [&](const auto& b) { return b.address == row.at("address"); });
            require(it != inboxes.end() && it->box.empty() && row.at("uidnext") == "1", "unexpected initial UID state");
            it->box = row.at("box_id");
            it->user = row.at("user_id");
            it->epoch = row.at("epoch");
        }
    }

    void cleanup(MySQLConnection& admin) {
        if (!accounts_created) return;
        if (!admin.begin_transaction()) db_error(admin, "fixture cleanup BEGIN failed");
        try {
            exec(admin, "DELETE FROM mails WHERE body_path='" + tag + "' AND id IN (" + ids + ")");
            exec(admin, "DELETE FROM users WHERE name='" + tag + "' AND mail_address IN (" + addresses + ")");
        } catch (...) {
            if (!admin.rollback()) admin.disconnect();
            throw;
        }
        if (!admin.commit()) { admin.disconnect(); throw std::runtime_error("fixture cleanup COMMIT uncertain"); }
        require(query(admin, "SELECT 1 FROM users WHERE mail_address IN (" + addresses + ")")->get_row_count() == 0 &&
                query(admin, "SELECT 1 FROM mails WHERE body_path='" + tag + "' AND id IN (" + ids + ")")->get_row_count() == 0,
                "fixture cleanup did not reconcile");
        accounts_created = false;
    }

    void verify(MySQLConnection& admin, unsigned writers) const {
        const auto rows = query(admin, "SELECT m.id AS mail_id,r.id AS recipient_id,r.recipient,r.sender,r.status,"
            "m.subject,l.mailbox_id,l.user_id,q.uid,s.uidvalidity,s.uidnext FROM mails m "
            "JOIN mail_recipients r ON r.mail_id=m.id JOIN mail_mailbox l ON l.mail_id=m.id "
            "JOIN imap_mailbox_uid q ON q.mailbox_id=l.mailbox_id AND q.mail_mailbox_id=l.id "
            "JOIN imap_mailbox_state s ON s.mailbox_id=l.mailbox_id "
            "WHERE m.body_path='" + tag + "' AND m.id IN (" + ids + ")")->get_all_rows();
        const auto expected = count + inboxes.size();
        require(rows.size() == expected, "metadata/inbox/UID row counts differ from confirmed transactions");
        require(query(admin, "SELECT id FROM mails WHERE body_path='" + tag + "' AND id IN (" + ids + ")")->get_row_count()
                == expected, "unexpected owned mail rows");
        require(query(admin, "SELECT o.id FROM mail_outbox o JOIN mails m ON m.id=o.mail_id WHERE m.body_path='" +
                      tag + "' AND m.id IN (" + ids + ")")->get_row_count() == 0, "metadata benchmark created outbox rows");
        std::map<std::string, unsigned> index;
        for (unsigned i = 0; i < expected; ++i) index.emplace(std::to_string(messages[i].id), i);
        std::vector<std::set<unsigned>> uids(inboxes.size());
        for (const auto& row : rows) {
            const auto i = index.at(row.at("mail_id"));
            const auto& m = messages[i];
            const auto& box = inboxes[i % inboxes.size()];
            const auto uid = number(row.at("uid"), 1, static_cast<unsigned>(expected));
            const auto ordinal = i / inboxes.size() + 1;
            const auto end = 1 + expected / inboxes.size() + (i % inboxes.size() < expected % inboxes.size());
            require(index.erase(row.at("mail_id")) == 1 && row.at("recipient_id") == std::to_string(m.ids.front()) &&
                    row.at("sender") == sender && row.at("recipient") == box.address && row.at("subject") == m.subject &&
                    row.at("status") == "1" && row.at("mailbox_id") == box.box && row.at("user_id") == box.user &&
                    row.at("uidvalidity") == box.epoch && number(row.at("uidnext"), 2, expected + 1) == end &&
                    uid < end && (writers != 1 || uid == ordinal) && uids[i % inboxes.size()].insert(uid).second,
                    "mail identity, recipient or UID sequence mismatch");
        }
        require(index.empty(), "not all timed/warmup IDs were recovered");
    }
};

struct Timings {
    std::vector<double> tx, wait, total;
    unsigned commits = 0, writes = 0;
    Tick last{};
};

Json measure(const DbConfig& config, const Fixture& fixture, unsigned writers, unsigned batch, bool multi, unsigned rate) {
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
    try {
        for (unsigned w = 0; w < writers; ++w) threads.emplace_back([&, w] {
            bool announced = false;
            try {
                auto conn = config.connect();
                ready[w].set_value();
                announced = true;
                const auto arrivals = starting.get();
                auto& out = results[w];
                for (unsigned i = w; i < fixture.count;) {
                    const auto n = arrivals.group(i, std::min(batch, (fixture.count - i + writers - 1) / writers));
                    const auto admitted = Clock::now();
                    transaction(*conn, fixture.messages, warm + i, writers, n, multi);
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
    } catch (...) {
        begin.set_exception(std::current_exception());
        for (auto& t : threads) t.join();
        throw;
    }
    const auto start = Clock::now();
    begin.set_value({start, rate});
    for (auto& t : threads) t.join();
    for (auto& error : errors) if (error) std::rethrow_exception(error);
    Timings merged;
    for (auto& out : results) {
        merged.commits += out.commits;
        merged.writes += out.writes;
        merged.last = std::max(merged.last, out.last);
        merged.tx.insert(merged.tx.end(), out.tx.begin(), out.tx.end());
        merged.wait.insert(merged.wait.end(), out.wait.begin(), out.wait.end());
        merged.total.insert(merged.total.end(), out.total.begin(), out.total.end());
    }
    require(merged.total.size() == fixture.count && merged.commits > 0 &&
            merged.writes == 3 * (multi ? merged.commits : fixture.count), "transaction counters did not reconcile");
    const auto elapsed = ms(start, merged.last) / 1000.0;
    return {{"mode", multi ? "multi" : "rowwise"}, {"inboxes", warm}, {"writers", writers},
            {"messages", fixture.count}, {"batch_limit", batch}, {"offered_rate", rate}, {"elapsed_s", elapsed},
            {"commits", merged.commits}, {"dml", merged.writes}, {"messages_per_s", fixture.count / elapsed},
            {"messages_per_commit", double(fixture.count) / merged.commits},
            {"transaction", percentiles(std::move(merged.tx))}, {"scheduled_wait", percentiles(std::move(merged.wait))},
            {"arrival_to_commit", percentiles(std::move(merged.total))}};
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 8 || std::string_view(argv[1]) != "--loopback-worktree")
        throw std::runtime_error("usage: smtp_metadata_stage_bench --loopback-worktree rowwise|multi hot|spread count batch writers rate(0=pre-fed)");
    const std::string_view mode = argv[2], shape = argv[3];
    require((mode == "rowwise" || mode == "multi") && (shape == "hot" || shape == "spread"), "invalid metadata mode");
    const auto count = number(argv[4], 1, 4096), batch = number(argv[5], 1, 16);
    const auto writers = number(argv[6], 1, 4), rate = number(argv[7], 0, 100'000);
    require((writers == 1 || (writers == 4 && batch == 1 && !rate && mode == "rowwise" && count >= writers)) &&
            (rate == 0 || rate >= 100), "only the pre-fed rowwise B=1 control supports four writers");
    const auto config = DbConfig::load();
    auto admin = config.connect();
    Fixture fixture(count, shape == "hot" ? 1 : 64);
    try {
        fixture.provision(*admin);
        for (unsigned i = 0; i < fixture.inboxes.size(); ++i)
            transaction(*admin, fixture.messages, i, 1, 1, false);
        auto result = measure(config, fixture, writers, batch, mode == "multi", rate);
        if (count <= 128) { // Keep the rollback smoke outside the measured transaction stream.
            transaction(*admin, fixture.messages, count + fixture.inboxes.size(), 1, 1, mode == "multi", false);
        }
        fixture.verify(*admin, writers);
        result["verified"] = count;
        fixture.cleanup(*admin);
        std::cout << "SMTP_METADATA_STAGE " << result.dump() << '\n';
    } catch (...) {
        try { if (fixture.accounts_created) fixture.cleanup(*config.connect()); }
        catch (...) { std::cerr << "owned fixture cleanup failed: " << fixture.tag << '\n'; }
        throw;
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "smtp_metadata_stage_bench: " << e.what() << '\n';
    return 1;
}
