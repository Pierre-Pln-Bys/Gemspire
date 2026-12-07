// Tests du serveur en ligne : lance un vrai serveur (connexion de test), deux
// joueurs se connectent, refusent de mauvais coups, jouent une partie complète
// avec l'IA, et on vérifie Elo, classement et informations cachées.
// Lancer avec : make test-server
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <chrono>
#include <thread>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include "../server/app.hpp"
#include "../server/epsilon.hpp"
#include "../src/ai.hpp"
#include "../src/elo.hpp"
#include "../src/move_json.hpp"
#include "../src/save.hpp"
#include "../src/season_pass.hpp"
#include "../src/version.hpp"

using nlohmann::json;

const int PORT = 18431;

static json get(httplib::Client& client, const std::string& path, const std::string& token, int expected = 200)
{
    httplib::Headers headers = {{"Authorization", "Bearer " + token}};
    auto response = client.Get(path, headers);
    assert(response);
    if (response->status != expected) {
        std::cerr << "GET " << path << " : " << response->status << " " << response->body << "\n";
    }
    assert(response->status == expected);
    return json::parse(response->body, nullptr, false);
}

static json post(httplib::Client& client, const std::string& path, const std::string& token, const json& body,
                 int expected = 200)
{
    httplib::Headers headers = {{"Authorization", "Bearer " + token}};
    auto response = client.Post(path, headers, body.dump(), "application/json");
    assert(response);
    if (response->status != expected) {
        std::cerr << "POST " << path << " : " << response->status << " " << response->body << "\n";
    }
    assert(response->status == expected);
    return json::parse(response->body, nullptr, false);
}

// Connexion de test : comme le jeu, on ouvre /auth/dev/start (avec un secret),
// puis on interroge /auth/poll en présentant ce même secret.
static std::string login(httplib::Client& client, const std::string& name, const std::string& login_id,
                         const std::string& as = "")
{
    std::string verifier = "v" + login_id;  // secret quelconque (alphanumérique)
    auto page = client.Get("/auth/dev/start?login=" + login_id + "&name=" + name
                           + "&verifier=" + verifier + (as.empty() ? "" : "&as=" + as));
    assert(page && page->status == 200);
    json poll = get(client, "/auth/poll?login=" + login_id + "&verifier=" + verifier, "");
    assert(poll["status"] == "done");
    // Le jeton n'est donné qu'une fois
    assert(get(client, "/auth/poll?login=" + login_id + "&verifier=" + verifier, "")["status"] == "pending");
    return poll["token"];
}

// Calendrier des saisons : minuit à Paris le 1er janvier, mars, mai, juillet,
// septembre et novembre (heure d'hiver ou d'été), strictement après `now`
static void test_season_calendar()
{
    assert(next_season_change(1795561200) == 1798758000);  // 25/11/2026 -> 1/1/2027 (23 h UTC)
    assert(next_season_change(1803852000) == 1803855600);  // 28/2/2027 23 h -> 1/3/2027
    assert(next_season_change(1809118800) == 1809122400);  // 30/4/2027 23 h -> 1/5/2027 (22 h UTC, été)
    assert(next_season_change(1809122400) == 1814392800);  // pile au changement -> le suivant (1/7)
    assert(next_season_change(1851368400) == 1851372000);  // 31/8/2028 -> 1/9/2028
    assert(next_season_change(1825020000) == 1825023600);  // 31/10/2027 23 h -> 1/11/2027 (hiver)
    assert(next_season_change(1830290400) == 1830294000);  // 31/12/2027 23 h -> 1/1/2028
    // Toujours deux mois au plus
    for (long long now = 1795561200; now < 1795561200 + 3LL * 365 * 86400; now += 86400 * 7) {
        long long change = next_season_change(now);
        assert(change > now && change - now <= 62LL * 86400);
    }
}

// Passe de saison au niveau du stockage : XP, bonus du jour, limite des
// amicales, défis de la semaine, objets débloqués, objets portés
static void test_pass_store()
{
    std::remove("tests/test_pass.db");
    Store store("tests/test_pass.db");
    assert(store.ok());
    int alice = store.find_or_create_account("dev", "alice-pass");
    Game game({"Alice", "Bob"}, 3, Mode::Quick);
    game.set_controller(0, Controller::AiMedium);
    game.set_controller(1, Controller::AiMedium);
    while (!game.is_over()) {
        assert(ai_play(game).empty());
    }
    long long day = 1795392000;  // lundi 23/11/2026, 0 h UTC
    int total = 0;                     // toute l'XP gagnée
    std::vector<std::string> unlocked; // tous les objets débloqués
    auto play = [&](const std::string& kind, bool won, long long at) {
        PassGain gain = store.add_game_to_pass(alice, 1, kind, won, game, 0, at);
        total += gain.xp;
        unlocked.insert(unlocked.end(), gain.unlocked.begin(), gain.unlocked.end());
        int challenges = 0;
        for (const std::string& code : gain.challenges_done) {
            challenges += find_challenge(code)->xp;
        }
        return gain.xp - challenges;  // XP sans les défis terminés
    };
    // Première partie du jour (classée, gagnée) : 150 + bonus du jour 150
    assert(play("ranked", true, day + 3600) == 150 + PASS_DAILY_BONUS_XP);
    // Deuxième partie du même jour : pas de bonus
    assert(play("ranked", false, day + 7200) == 100);
    // Amicales : 50 XP, seulement PASS_FRIENDLY_PER_DAY fois par jour
    int friendly = 0;
    for (int i = 0; i < PASS_FRIENDLY_PER_DAY + 2; i++) {
        friendly += play("friendly", false, day + 8000 + i);
    }
    assert(friendly == 50 * PASS_FRIENDLY_PER_DAY);
    PassState state = store.pass_state(alice, 1, day + 9000);
    assert(state.xp == total);
    assert(state.challenges.size() == PASS_CHALLENGES_PER_WEEK && state.week_ends_at == day + 7 * 86400);
    // Le lendemain : de nouveau le bonus du jour
    assert(play("season", true, day + 86400 + 60) == 150 + PASS_DAILY_BONUS_XP);
    // Assez de parties pour plusieurs paliers : un objet par palier pair, une seule fois
    for (int i = 2; i < 22; i++) {
        play("season", true, day + 86400 * i);
    }
    state = store.pass_state(alice, 1, day + 86400 * 30);
    int tier = pass_tier(state.xp);
    assert(state.xp == total && tier >= 4 && static_cast<int>(unlocked.size()) == tier / 2 && state.owned == unlocked);
    Cosmetic title;
    assert(pass_reward(1, 2, title) && title.kind == CosmeticKind::Title && state.owned[0] == title.code);
    // Objets portés : seulement les siens, de la bonne sorte
    assert(store.equip(alice, "title", title.code).empty() && store.equipped(alice)["title"] == title.code);
    assert(!store.equip(alice, "frame", title.code).empty());          // mauvaise sorte
    assert(!store.equip(alice, "title", "s1.title.3").empty());        // pas encore à lui
    assert(!store.equip(alice, "title", "s1.title.99").empty());       // n'existe pas
    assert(!store.equip(alice, "reaction", "s1.reaction.0").empty());  // les réactions ne se portent pas
    assert(!store.equip(alice, "hat", "").empty());
    assert(store.equip(alice, "title", "").empty() && store.equipped(alice).count("title") == 0);
    // Saison suivante : le passe repart de zéro, les objets restent
    assert(store.pass_state(alice, 2, day + 86400 * 70).xp == 0);
    assert(store.pass_state(alice, 2, day + 86400 * 70).owned.size() == unlocked.size());
    std::remove("tests/test_pass.db");
    std::remove("tests/test_pass.db-wal");
    std::remove("tests/test_pass.db-shm");
}

// --- Connexion unique Epsilon Forge : jetons EdDSA signés comme epsilon-auth le fait
static std::string b64url(const std::string& in)
{
    static const char* abc = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    unsigned int buffer = 0;
    int bits = 0;
    for (unsigned char c : in) {
        buffer = (buffer << 8) | c;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(abc[(buffer >> bits) & 63]);
        }
    }
    if (bits > 0) {
        out.push_back(abc[(buffer << (6 - bits)) & 63]);
    }
    return out;
}

static std::string public_pem(EVP_PKEY* key)
{
    BIO* bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PUBKEY(bio, key);
    char* data = nullptr;
    long size = BIO_get_mem_data(bio, &data);
    std::string pem(data, static_cast<size_t>(size));
    BIO_free(bio);
    return pem;
}

static std::string sign_token(EVP_PKEY* key, const json& claims)
{
    std::string body = b64url(R"({"alg":"EdDSA","typ":"JWT"})") + "." + b64url(claims.dump());
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    assert(EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key) == 1);
    unsigned char sig[64];
    size_t len = sizeof(sig);
    assert(EVP_DigestSign(ctx, sig, &len, reinterpret_cast<const unsigned char*>(body.data()), body.size()) == 1);
    EVP_MD_CTX_free(ctx);
    return body + "." + b64url(std::string(reinterpret_cast<char*>(sig), len));
}

static void test_epsilon_login()
{
    EVP_PKEY* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    EVP_PKEY* other = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    assert(key && other);
    const std::string iss = "https://account.example.test";
    long long now = std::time(nullptr);
    auto claims = [&](const std::string& state, const std::string& aud = "gemspire", long long exp_offset = 60) {
        return json({{"iss", iss}, {"aud", aud}, {"sub", "123456789012"}, {"username", "pierre"}, {"name", "Pierre"},
                     {"state", state}, {"iat", now}, {"exp", now + exp_offset}, {"jti", "j" + state}});
    };

    // Vérification seule
    std::string decoded;
    assert(epsilon::base64url_decode(b64url("Gemspire!"), decoded) && decoded == "Gemspire!");
    assert(!epsilon::base64url_decode("pas=valide", decoded));
    json out;
    std::string pem = public_pem(key);
    assert(epsilon::verify_token(sign_token(key, claims("s1")), pem, iss, "gemspire", now, out).empty());
    assert(out["sub"] == "123456789012");
    assert(!epsilon::verify_token(sign_token(other, claims("s1")), pem, iss, "gemspire", now, out).empty());
    assert(!epsilon::verify_token(sign_token(key, claims("s1", "wikicollector")), pem, iss, "gemspire", now, out).empty());
    assert(!epsilon::verify_token(sign_token(key, claims("s1", "gemspire", -60)), pem, iss, "gemspire", now, out).empty());
    assert(!epsilon::verify_token("a.b", pem, iss, "gemspire", now, out).empty());
    std::string forged = sign_token(key, claims("s1"));
    forged[forged.find('.') + 3] ^= 1;  // contenu modifié, signature d'origine
    assert(!epsilon::verify_token(forged, pem, iss, "gemspire", now, out).empty());

    // Parcours sur un vrai serveur : /auth/begin → /auth/discord/start (vers epsilon-auth) → /auth/epsilon/callback
    std::remove("tests/test_server_epsilon.db");
    ServerConfig config;
    config.port = PORT + 2;
    config.database = "tests/test_server_epsilon.db";
    config.discord_client_id = "fake-discord-client";
    config.public_url = "http://127.0.0.1";
    config.min_version = SPLENDOR_VERSION;
    config.rate_limit = 0;
    config.epsilon_auth_url = iss;
    config.epsilon_public_key = pem;
    ServerApp app(config);
    assert(app.ok());
    httplib::Server server;
    app.setup_routes(server);
    std::thread thread([&]() { server.listen("127.0.0.1", PORT + 2); });
    server.wait_until_ready();
    httplib::Client client("127.0.0.1", PORT + 2);
    client.set_default_headers({{"X-Splendor-Version", SPLENDOR_VERSION}});
    client.set_follow_location(false);

    auto begin = [&](const std::string& lid) {
        auto body = json({{"provider", "discord"}, {"login", lid}, {"verifier", "v" + lid}}).dump();
        auto r = client.Post("/auth/begin", body, "application/json");
        assert(r && r->status == 200);
    };
    auto poll = [&](const std::string& lid) { return get(client, "/auth/poll?login=" + lid + "&verifier=v" + lid, ""); };
    auto back = [&](const std::string& lid, const std::string& token) {
        auto r = client.Get("/auth/epsilon/callback?state=" + lid + "&token=" + token);
        assert(r);
        return r->body;
    };

    // Départ : vers epsilon-auth, avec l'identifiant de connexion comme état
    std::string lid = "epsilonepsilon0000000001";
    begin(lid);
    auto start = client.Get("/auth/discord/start?login=" + lid);
    assert(start && start->status == 302);
    assert(start->get_header_value("Location") == iss + "/authorize?app=gemspire&state=" + lid);
    // Le retour Discord direct est fermé (il contournerait la vérification d'appartenance)
    auto direct = client.Get("/auth/discord/callback?state=" + lid + "&code=x");
    assert(direct && direct->body.find("Sign-in failed") != std::string::npos);
    assert(poll(lid)["status"] == "pending");
    // Bon jeton : session ouverte, compte Discord trouvé ou créé
    std::string good = sign_token(key, claims(lid));
    assert(back(lid, good).find("Signed in") != std::string::npos);
    json done = poll(lid);
    assert(done["status"] == "done");
    std::string token = done["token"];
    assert(!token.empty());
    get(client, "/me", token);
    // Le même jeton ne resert pas
    assert(back(lid, good).find("Sign-in expired") != std::string::npos);
    // Même compte Discord à la connexion suivante
    std::string lid2 = "epsilonepsilon0000000002";
    begin(lid2);
    back(lid2, sign_token(key, claims(lid2)));
    json again = poll(lid2);
    assert(again["status"] == "done");
    assert(get(client, "/me", again["token"])["id"] == get(client, "/me", token)["id"]);

    // Refus : autre clé, autre jeu, état d'une autre connexion, jeton expiré
    const std::vector<std::pair<std::string, std::string>> refused = {
        {"epsilonepsilon0000000003", sign_token(other, claims("epsilonepsilon0000000003"))},
        {"epsilonepsilon0000000004", sign_token(key, claims("epsilonepsilon0000000004", "wikicollector"))},
        {"epsilonepsilon0000000005", sign_token(key, claims("epsilonepsilon0000000099"))},
        {"epsilonepsilon0000000006", sign_token(key, claims("epsilonepsilon0000000006", "gemspire", -60))},
    };
    for (const auto& [id, bad] : refused) {
        begin(id);
        assert(back(id, bad).find("Sign-in failed") != std::string::npos);
        assert(poll(id)["status"] == "error");
    }

    server.stop();
    thread.join();
    EVP_PKEY_free(key);
    EVP_PKEY_free(other);
    std::remove("tests/test_server_epsilon.db");
}

int main()
{
    test_season_calendar();
    test_epsilon_login();
    test_pass_store();
    std::remove("tests/test_server.db");
    ServerConfig config;
    config.port = PORT;
    config.database = "tests/test_server.db";
    config.dev_login = true;
    config.wait_seconds = 1;
    config.bot_key = "cle-de-test-du-bot";
    config.min_version = SPLENDOR_VERSION;
    config.turn_seconds = 1;  // l'horloge n'avance que quand le test appelle app.tick()
    config.admin_discord_ids = {"777"};
    config.rate_limit = 0;  // pas de limite de débit : le test enchaîne beaucoup de requêtes
    // Faux jeu navigateur pour /play
    std::filesystem::create_directories("tests/web_test");
    std::ofstream("tests/web_test/index.html") << "<title>jeu web</title>";
    config.web_dir = "tests/web_test";
    ServerApp app(config);
    assert(app.ok());
    httplib::Server server;
    app.setup_routes(server);
    std::thread thread([&]() { server.listen("127.0.0.1", PORT); });
    server.wait_until_ready();

    // --- Version du jeu : sans en-tête ou trop ancienne, refusé (426) ; le site,
    //     le classement public et le bot ne sont pas concernés
    {
        httplib::Client old_game("127.0.0.1", PORT);
        auto refused_config = old_game.Get("/config");
        assert(refused_config && refused_config->status == 426);
        assert(json::parse(refused_config->body)["min_version"] == SPLENDOR_VERSION);
        auto too_old = old_game.Get("/me", {{"X-Splendor-Version", "1.0.0"}});
        assert(too_old && too_old->status == 426);
        auto garbage = old_game.Get("/me", {{"X-Splendor-Version", "9.x.0"}});
        assert(garbage && garbage->status == 426);
        auto newer = old_game.Get("/config", {{"X-Splendor-Version", "99.0.0"}});
        assert(newer && newer->status == 200);
        assert(old_game.Get("/leaderboard")->status == 200);
        assert(old_game.Get("/")->status == 200);
        assert(old_game.Get("/health")->status == 200);
        // Icônes du site, accessibles sans en-tête de version (navigateurs)
        auto icon = old_game.Get("/favicon.ico");
        assert(icon && icon->status == 200 && icon->get_header_value("Content-Type") == "image/x-icon");
        auto touch_icon = old_game.Get("/apple-touch-icon.png");
        assert(touch_icon && touch_icon->status == 200 && touch_icon->body.substr(1, 3) == "PNG");
        assert(old_game.Get("/")->body.find("/favicon.ico") != std::string::npos);
        // Référencement : adresse officielle par langue, hreflang, aperçu de partage,
        // fiche « jeu vidéo », plan du site et robots.txt
        std::string home = old_game.Get("/?lang=fr")->body;
        assert(home.find("<link rel=\"canonical\" href=\"" + config.public_url + "/?lang=fr\">") != std::string::npos);
        assert(home.find("hreflang=\"en\" href=\"" + config.public_url + "/?lang=en\"") != std::string::npos);
        assert(home.find("hreflang=\"x-default\"") != std::string::npos);
        assert(home.find("og:image\" content=\"" + config.public_url + "/og-image.jpg") != std::string::npos);
        assert(home.find("\"@type\":\"VideoGame\"") != std::string::npos);
        auto og = old_game.Get("/og-image.jpg");
        assert(og && og->status == 200 && og->get_header_value("Content-Type") == "image/jpeg"
               && og->body.substr(0, 3) == "\xFF\xD8\xFF");
        std::string sitemap = old_game.Get("/sitemap.xml")->body;
        assert(sitemap.find("<loc>" + config.public_url + "/leaderboard?lang=fr</loc>") != std::string::npos
               && sitemap.find("<loc>" + config.public_url + "/play/</loc>") != std::string::npos);
        assert(old_game.Get("/robots.txt")->body.find("Sitemap: " + config.public_url + "/sitemap.xml")
               != std::string::npos);
        // /play : redirection vers /play/ (paramètres gardés) ; dans l'Activité
        // Discord (frame_id), la page est servie directement, sans redirection
        old_game.set_follow_location(false);
        auto play = old_game.Get("/play?lang=fr");
        assert(play && play->status == 302 && play->get_header_value("Location") == "/play/?lang=fr");
        auto activity = old_game.Get("/play?frame_id=f&instance_id=i");
        assert(activity && activity->status == 200 && activity->body.find("jeu web") != std::string::npos);
        assert(old_game.Get("/play/")->body.find("jeu web") != std::string::npos);
    }

    httplib::Client client("127.0.0.1", PORT);
    client.set_read_timeout(5);
    client.set_default_headers({{"X-Splendor-Version", SPLENDOR_VERSION}});

    // --- Comptes et pseudos
    std::string alice = login(client, "alice", "aaaaaaaaaaaaaaaaaaaaaaaa");
    std::string bob = login(client, "bob", "bbbbbbbbbbbbbbbbbbbbbbbb");

    // --- H1 : prise de compte. /auth/poll ne remet le jeton qu'avec le bon secret ;
    //     connaître l'identifiant de connexion seul (lien, Referer, journaux) ne suffit plus.
    {
        std::string lid = "hhhhhhhhhhhhhhhhhhhhhhhh";
        std::string secret = "topsecrettopsecret123456";
        assert(client.Get("/auth/dev/start?login=" + lid + "&name=mallory&verifier=" + secret)->status == 200);
        // Sans secret, ou avec un mauvais secret : le jeton n'est pas donné (reste « pending »)
        assert(get(client, "/auth/poll?login=" + lid, "")["status"] == "pending");
        assert(get(client, "/auth/poll?login=" + lid + "&verifier=mauvaismauvaismauvais1", "")["status"] == "pending");
        // Avec le bon secret : jeton remis et utilisable
        json done = get(client, "/auth/poll?login=" + lid + "&verifier=" + secret, "");
        assert(done["status"] == "done" && done.contains("token"));
        assert(get(client, "/me", done["token"].get<std::string>())["id"] != 0);
        // Jeton donné une seule fois (l'entrée est ensuite effacée)
        assert(get(client, "/auth/poll?login=" + lid + "&verifier=" + secret, "")["status"] == "pending");
        // Un /auth/<fournisseur>/start non préparé par /auth/begin ne redirige pas vers l'OAuth
        auto not_begun = client.Get("/auth/discord/start?login=zzzzzzzzzzzzzzzzzzzzzzzz");
        assert(not_begun && not_begun->status != 302);
    }

    // --- H1 (suite) : /auth/begin prépare le secret ; /auth/start redirige alors vers
    //     l'OAuth, sans prompt=none. Serveur isolé (client Discord factice) : begin et
    //     start ne font aucun appel réseau (seul le callback en ferait).
    {
        std::remove("tests/test_server_oauth.db");
        ServerConfig oauth_config;
        oauth_config.port = PORT + 1;
        oauth_config.database = "tests/test_server_oauth.db";
        oauth_config.discord_client_id = "fake-discord-client";
        oauth_config.public_url = "http://127.0.0.1";
        oauth_config.min_version = SPLENDOR_VERSION;
        ServerApp oauth_app(oauth_config);
        assert(oauth_app.ok());
        httplib::Server oauth_server;
        oauth_app.setup_routes(oauth_server);
        std::thread oauth_thread([&]() { oauth_server.listen("127.0.0.1", PORT + 1); });
        oauth_server.wait_until_ready();
        httplib::Client oauth("127.0.0.1", PORT + 1);
        oauth.set_default_headers({{"X-Splendor-Version", SPLENDOR_VERSION}});
        oauth.set_follow_location(false);

        std::string lid = "oauthoauthoauthoauth1234";
        std::string secret = "secretsecretsecret567890";
        // start avant begin : refusé (pas de redirection)
        assert(oauth.Get("/auth/discord/start?login=" + lid)->status != 302);
        // begin enregistre le secret et renvoie l'identifiant
        auto begin_json = json({{"provider", "discord"}, {"login", lid}, {"verifier", secret}}).dump();
        auto begun = oauth.Post("/auth/begin", begin_json, "application/json");
        assert(begun && begun->status == 200 && json::parse(begun->body)["login"] == lid);
        // start après begin : redirige vers Discord, avec le state, et SANS prompt=none
        auto redirect = oauth.Get("/auth/discord/start?login=" + lid);
        assert(redirect && redirect->status == 302);
        std::string location = redirect->get_header_value("Location");
        assert(location.find("discord.com") != std::string::npos);
        assert(location.find("state=" + lid) != std::string::npos);
        assert(location.find("prompt=none") == std::string::npos);
        // Un second begin sur le même identifiant ne remplace pas le secret (vol de jeton)
        auto hijack = json({{"provider", "discord"}, {"login", lid}, {"verifier", "attackerattackerattacker"}}).dump();
        assert(oauth.Post("/auth/begin", hijack, "application/json")->status == 409);
        // begin refuse un identifiant invalide (trop court)
        auto bad = json({{"provider", "discord"}, {"login", "court"}, {"verifier", secret}}).dump();
        assert(oauth.Post("/auth/begin", bad, "application/json")->status == 400);

        oauth_server.stop();
        oauth_thread.join();
    }

    // --- L5 : limitation de débit par IP et plafond de connexions en attente.
    //     Serveur isolé avec des limites basses (le serveur principal ne limite pas).
    {
        std::remove("tests/test_server_rate.db");
        ServerConfig rate_config;
        rate_config.port = PORT + 2;
        rate_config.database = "tests/test_server_rate.db";
        rate_config.dev_login = true;
        rate_config.discord_client_id = "fake-discord-client";
        rate_config.min_version = SPLENDOR_VERSION;
        rate_config.rate_limit = 5;        // 5 requêtes/minute par IP
        rate_config.max_pending_logins = 2;  // au plus 2 connexions en attente
        ServerApp rate_app(rate_config);
        assert(rate_app.ok());
        httplib::Server rate_server;
        rate_app.setup_routes(rate_server);
        std::thread rate_thread([&]() { rate_server.listen("127.0.0.1", PORT + 2); });
        rate_server.wait_until_ready();
        httplib::Client rc("127.0.0.1", PORT + 2);
        rc.set_default_headers({{"X-Splendor-Version", SPLENDOR_VERSION}});

        auto begin = [&](const std::string& id) {
            auto body = json({{"provider", "discord"}, {"login", id}, {"verifier", "verifierverifier1234"}}).dump();
            return rc.Post("/auth/begin", body, "application/json");
        };
        // Plafond : 2 connexions en attente acceptées, la 3e est refusée (429)
        assert(begin("rate0000000000000000")->status == 200);
        assert(begin("rate1111111111111111")->status == 200);
        auto capped = begin("rate2222222222222222");
        assert(capped && capped->status == 429
               && json::parse(capped->body)["error"].get<std::string>().find("in progress") != std::string::npos);
        // Débit : 5 requêtes/minute par IP (3 begin déjà faits) ; la 6e requête est refusée
        assert(rc.Get("/auth/poll?login=rate0000000000000000")->status == 200);  // 4e
        assert(rc.Get("/auth/poll?login=rate0000000000000000")->status == 200);  // 5e
        auto throttled = rc.Get("/auth/poll?login=rate0000000000000000");        // 6e
        assert(throttled && throttled->status == 429
               && json::parse(throttled->body)["error"].get<std::string>().find("Slow down") != std::string::npos);

        rate_server.stop();
        rate_thread.join();
    }
    get(client, "/me", "faux-jeton", 401);
    assert(get(client, "/me", alice)["pseudo"] == "");
    post(client, "/lobbies", alice, {{"mode", "rapide"}, {"seats", 2}}, 403);  // pas encore de pseudo
    // Activité Discord : requête mal formée refusée (pas d'application Discord configurée dans le test)
    post(client, "/auth/discord/activity", "", json::object(), 400);
    post(client, "/auth/discord/activity", "", {{"code", "abc"}}, 400);
    post(client, "/me/pseudo", alice, {{"pseudo", "a"}}, 400);                 // trop court
    post(client, "/me/pseudo", alice, {{"pseudo", "Alice<script>"}}, 400);     // caractères interdits
    post(client, "/me/pseudo", alice, {{"pseudo", "Alice"}});
    post(client, "/me/pseudo", bob, {{"pseudo", "alice"}}, 400);               // déjà pris (sans casse)
    post(client, "/me/pseudo", bob, {{"pseudo", "Bob l'éponge"}}, 400);        // apostrophe interdite
    post(client, "/me/pseudo", bob, {{"pseudo", "Bébert"}});
    assert(get(client, "/me", bob)["elo"] == 1000);

    // --- Amis : demande, liste des deux côtés, acceptation, statut, retrait
    post(client, "/friends/add", alice, {{"pseudo", "personne"}}, 404);
    post(client, "/friends/add", alice, {{"pseudo", "alice"}}, 400);               // soi-même
    post(client, "/friends/add", alice, {{"pseudo", "bébert"}});
    assert(get(client, "/friends", alice)["friends"][0]["relation"] == "outgoing");
    assert(get(client, "/friends", bob)["friends"][0]["relation"] == "incoming");
    post(client, "/friends/add", bob, {{"pseudo", "Alice"}});
    {
        json mine = get(client, "/friends", alice)["friends"];
        assert(mine.size() == 1 && mine[0]["relation"] == "friend" && mine[0]["pseudo"] == "Bébert");
        assert(mine[0]["status"] == "online");                                       // il vient de jouer une requête
    }
    // Défi amical : salon de 2 créé, l'ami reçoit une notification avec le code
    {
        long before = get(client, "/me/notifications", bob)["last"];
        std::string duel = post(client, "/friends/challenge", alice, {{"pseudo", "bébert"}, {"mode", "rapide"}})["code"];
        assert(duel.size() == 5 && get(client, "/lobbies/" + duel, alice)["members"].size() == 1);
        json notes = get(client, "/me/notifications?since=" + std::to_string(before), bob)["notifications"];
        assert(notes.size() == 1 && notes[0]["type"] == "challenge" && notes[0]["code"] == duel
               && notes[0]["from"] == "Alice");
        post(client, "/friends/challenge", alice, {{"pseudo", "personne"}}, 404);
        post(client, "/lobbies/" + duel + "/leave", alice, json::object());
    }
    post(client, "/friends/remove", bob, {{"pseudo", "Alice"}});
    post(client, "/friends/challenge", alice, {{"pseudo", "bébert"}}, 404);  // plus amis
    assert(get(client, "/friends", alice)["friends"].empty());

    // --- Activité Discord : la même instance donne le même salon (4 places)
    std::string shared = post(client, "/lobbies/activity", alice, {{"instance", "i-123"}})["code"];
    assert(post(client, "/lobbies/activity", bob, {{"instance", "i-123"}})["code"] == shared);
    assert(get(client, "/lobbies/" + shared, alice)["members"].size() == 2);
    assert(post(client, "/lobbies/activity", alice, {{"instance", "autre"}})["code"] != shared);
    post(client, "/lobbies/activity", alice, {{"instance", "<x>"}}, 400);
    post(client, "/lobbies/" + shared + "/leave", bob, json::object());

    // --- Salon
    std::string code = post(client, "/lobbies", alice, {{"mode", "rapide"}, {"seats", 2}})["code"];
    assert(code.size() == 5);
    post(client, "/lobbies/ZZZZZ/join", bob, json::object(), 400);
    post(client, "/lobbies/" + code + "/start", alice, json::object(), 400);  // seule
    post(client, "/lobbies/" + code + "/join", bob, json::object());
    post(client, "/lobbies/" + code + "/start", bob, json::object(), 400);    // pas l'hôte
    json lobby = get(client, "/lobbies/" + code, bob);
    assert(lobby["members"].size() == 2);
    int game_id = post(client, "/lobbies/" + code + "/start", alice, json::object())["game_id"];
    assert(game_id > 0 && get(client, "/lobbies/" + code, alice)["game_id"] == game_id);
    // Parties à regarder, et statut « en partie » (avec le numéro) pour les amis
    {
        json live = get(client, "/games/live", bob)["games"];
        assert(!live.empty() && live[0]["id"] == game_id && live[0]["players"].size() == 2);
        post(client, "/friends/add", alice, {{"pseudo", "Bébert"}});
        post(client, "/friends/add", bob, {{"pseudo", "Alice"}});
        json friends = get(client, "/friends", alice)["friends"];
        assert(friends[0]["status"] == "playing" && friends[0]["game_id"] == game_id);
        post(client, "/friends/remove", alice, {{"pseudo", "Bébert"}});
    }

    // --- Coups invalides
    std::string path = "/games/" + std::to_string(game_id);
    // --- Chat : texte nettoyé, réaction, refus (vide, trop long, spam, pas joueur)
    post(client, path + "/chat", alice, {{"text", "  Bonne chance\n!  "}});
    post(client, path + "/chat", bob, {{"reaction", 0}});
    post(client, path + "/chat", alice, {{"text", "encore"}}, 400);              // trop vite
    post(client, path + "/chat", bob, {{"text", "   "}}, 400);
    post(client, path + "/chat", bob, {{"text", std::string(121, 'x')}}, 400);
    post(client, path + "/chat", bob, {{"reaction", REACTION_COUNT}}, 400);
    {
        // Pas de l'UTF-8 : envoyé brut (la bibliothèque JSON refuse de l'écrire)
        auto raw_chat = client.Post(path + "/chat", {{"Authorization", "Bearer " + bob}}, "{\"text\": \"\xff\xfe\"}",
                                    "application/json");
        assert(raw_chat && raw_chat->status == 400);
    }
    {
        json chat = get(client, path, bob)["chat"];
        assert(chat.size() == 2 && chat[0]["text"] == "Bonne chance !" && chat[0]["seat"] == 0);
        assert(chat[1]["reaction"] == 0 && chat[1]["seat"] == 1);
    }
    json state = get(client, path, alice);
    int first = state["your_seat"] == 0 ? 0 : 1;
    assert(first == 0);
    post(client, path + "/move", bob, {{"type", "take"}, {"tokens", {1, 1, 1, 0, 0}}}, 400);  // pas son tour
    post(client, path + "/move", alice, {{"type", "take"}, {"tokens", {3, 0, 0, 0, 0}}}, 400);  // règles
    post(client, path + "/move", alice, {{"type", "voler"}}, 400);
    auto raw = client.Post(path + "/move", {{"Authorization", "Bearer " + alice}}, "{pas du json", "application/json");
    assert(raw && raw->status == 400);

    // Attente longue : sans changement, la réponse arrive après le délai avec la même version
    long version = state["version"];
    assert(get(client, path + "?since=" + std::to_string(version), alice)["version"] == version);

    // --- Partie complète : chaque joueur joue le coup de l'IA moyenne sur SA vue
    std::string tokens[2] = {alice, bob};
    int moves = 0;
    while (true) {
        json view = get(client, path, tokens[0]);
        if (view["over"]) {
            break;
        }
        std::unique_ptr<Game> mine;
        assert(load_game(view["save"], mine).empty());
        int seat = mine->current_index();
        json seat_view = get(client, path, tokens[seat]);
        std::unique_ptr<Game> game;
        assert(load_game(seat_view["save"], game).empty());
        Move move = ai_choose(*game, true);
        post(client, path + "/move", tokens[seat], move_to_json(move));
        assert(++moves < 2000);
    }
    json final_state = get(client, path, alice);
    assert(final_state["over"] == true);
    // Partie de salon : amicale, aucun Elo ne change
    std::vector<int> changes = final_state["elo_changes"];
    assert(final_state["kind"] == "friendly" && changes.size() == 2 && changes[0] == 0 && changes[1] == 0);
    post(client, path + "/move", alice, {{"type", "take"}, {"tokens", {1, 1, 1, 0, 0}}}, 400);  // terminée
    // Rediffusion : rejouer les actions enregistrées redonne exactement la même fin
    {
        int replay_id = final_state["replay_id"];
        assert(replay_id > 0);
        json replay = get(client, "/replays/" + std::to_string(replay_id), bob);
        std::unique_ptr<Game> replayed;
        int count = 0;
        assert(replay_game(replay, -1, replayed, count).empty() && count >= moves && replayed->is_over());
        std::unique_ptr<Game> served;
        assert(load_game(final_state["save"], served).empty());
        assert(replayed->round() == served->round());
        for (int p = 0; p < 2; p++) {
            assert(replayed->players()[p].score() == served->players()[p].score());
            assert(replayed->players()[p].cards.size() == served->players()[p].cards.size());
        }
        assert(replay_game(replay, 3, replayed, count).empty() && !replayed->is_over());
        json mine = get(client, "/me/games", alice)["games"];
        assert(mine[0]["id"] == replay_id && mine[0]["replay"] == true);
        get(client, "/replays/999999", bob, 404);
    }
    // Succès : « first_game » pour les deux, montré dans la partie et dans /me
    {
        json finished = get(client, path, alice);
        assert(finished["achievements"].size() == 2);
        json mine = get(client, "/me", alice)["achievements"];
        assert(std::find(mine.begin(), mine.end(), "first_game") != mine.end());
        assert(std::find(finished["achievements"][0].begin(), finished["achievements"][0].end(), "first_game")
               != finished["achievements"][0].end());
    }

    // Pas encore de partie classée : classements vides ; la partie amicale compte
    // quand même dans les parties jouées
    json leaderboard = get(client, "/leaderboard", "");
    assert(leaderboard["players"].empty() && leaderboard["season_players"].empty());
    assert(leaderboard["season_min_games"] == SEASON_MIN_GAMES && leaderboard["season_ends_at"] > 0);
    json me_after = get(client, "/me", alice);
    assert(me_after["elo"] == 1000 && me_after["games"] == 1 && me_after["rank"] == 0);

    // --- Temps écoulé et abandon : 3 tours manqués d'affilée = forfait
    {
        std::string timed = post(client, "/lobbies", alice, {{"mode", "rapide"}, {"seats", 2}})["code"];
        post(client, "/lobbies/" + timed + "/join", bob, json::object());
        int timed_id = post(client, "/lobbies/" + timed + "/start", alice, json::object())["game_id"];
        std::string timed_path = "/games/" + std::to_string(timed_id);
        json view = get(client, timed_path, alice);
        assert(view.contains("turn_seconds_left"));
        auto expire = [&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));
            app.tick();
        };
        expire();  // Alice (1 tour manqué)
        view = get(client, timed_path, alice);
        assert(view["missed"][0] == 1 && view["log"].back().get<std::string>().find("in time") != std::string::npos
           && view["log_fr"].back().get<std::string>().find("à temps") != std::string::npos);
        post(client, timed_path + "/move", bob, {{"type", "take"}, {"tokens", {1, 1, 1, 0, 0}}});
        expire();  // Alice (2)
        expire();  // Bob (1)
        expire();  // Alice (3) : abandon, Bob gagne
        view = get(client, timed_path, alice);
        assert(view["over"] == true && view["missed"][0] == 3 && view["missed"][1] == 1);
        std::vector<int> timed_changes = view["elo_changes"];
        assert(timed_changes[0] == 0 && timed_changes[1] == 0);  // amicale

        // Abandon volontaire
        std::string quit = post(client, "/lobbies", alice, {{"mode", "classique"}, {"seats", 2}})["code"];
        post(client, "/lobbies/" + quit + "/join", bob, json::object());
        int quit_id = post(client, "/lobbies/" + quit + "/start", alice, json::object())["game_id"];
        std::string quit_path = "/games/" + std::to_string(quit_id);
        post(client, quit_path + "/forfeit", "faux-jeton", json::object(), 401);
        post(client, quit_path + "/forfeit", bob, json::object());
        json quit_view = get(client, quit_path, alice);
        assert(quit_view["over"] == true);
        std::vector<int> quit_changes = quit_view["elo_changes"];
        assert(quit_changes[0] == 0 && quit_changes[1] == 0);  // amicale
        post(client, quit_path + "/forfeit", alice, json::object(), 400);  // déjà finie
    }

    // --- Informations cachées : Bob ne voit ni les pioches ni les réservées
    //     d'Alice ; un spectateur ne voit aucune pioche non plus
    std::string eve = login(client, "eve", "eeeeeeeeeeeeeeeeeeeeeeee");
    json spectator_view = get(client, path, eve);
    assert(spectator_view["your_seat"] == -1);
    std::string hidden = "card 0 0 0 0 0 0 0";
    for (const std::string& text : {get(client, path, bob)["save"].get<std::string>(),
                                    spectator_view["save"].get<std::string>()}) {
        // Entre « deck L » et « visible L », toutes les cartes sont cachées (une pioche
        // peut être vide en fin de partie : on regarde les trois)
        size_t count = 0;
        for (int level = 1; level <= 3; level++) {
            size_t deck = text.find("deck " + std::to_string(level) + " ");
            size_t visible = text.find("visible " + std::to_string(level) + " ");
            assert(deck != std::string::npos && visible != std::string::npos);
            std::string deck_part = text.substr(deck, visible - deck);
            for (size_t at = deck_part.find("card "); at != std::string::npos; at = deck_part.find("card ", at + 1)) {
                assert(deck_part.compare(at, hidden.size(), hidden) == 0);
                count++;
            }
        }
        assert(count > 0);
    }

    // --- Recherche de partie : deux joueurs du même mode et de la même file,
    //     d'Elo proche, partie lancée. File « Classé » : Elo global seulement.
    auto queue_game = [&](const std::string& kind, bool bob_loses = true) {
        post(client, "/matchmaking/join", alice, {{"mode", "rapide"}, {"kind", kind}});
        json matched = post(client, "/matchmaking/join", bob, {{"mode", "rapide"}, {"kind", kind}});
        assert(matched["status"] == "matched");
        assert(get(client, "/matchmaking", alice)["game_id"] == matched["game_id"]);
        std::string match_path = "/games/" + std::to_string(matched["game_id"].get<int>());
        post(client, match_path + "/forfeit", bob_loses ? bob : alice, json::object());  // abandon : l'autre gagne
        return get(client, match_path, alice);
    };
    {
        assert(get(client, "/matchmaking", alice)["status"] == "idle");
        json waiting = post(client, "/matchmaking/join", alice, {{"mode", "rapide"}});
        assert(waiting["status"] == "waiting" && waiting["kind"] == "ranked");
        post(client, "/matchmaking/leave", alice, json::object());
        assert(get(client, "/matchmaking", alice)["status"] == "idle");
        post(client, "/matchmaking/join", alice, {{"mode", "rapide"}, {"kind", "friendly"}}, 400);  // pas de file amicale
        post(client, "/matchmaking/join", alice, {{"mode", "rapide"}, {"kind", 3}}, 400);
        post(client, "/matchmaking/join", alice, {{"mode", "rapide"}});
        assert(post(client, "/matchmaking/join", bob, {{"mode", "classique"}})["status"] == "waiting");  // autre mode
        assert(post(client, "/matchmaking/join", bob, {{"mode", "rapide"}, {"kind", "season"}})["status"]
               == "waiting");                                                                          // autre file
        json matched = post(client, "/matchmaking/join", bob, {{"mode", "rapide"}});
        assert(matched["status"] == "matched");
        json found = get(client, "/matchmaking", alice);
        assert(found["status"] == "matched" && found["game_id"] == matched["game_id"]);
        std::string match_path = "/games/" + std::to_string(found["game_id"].get<int>());
        assert(get(client, match_path, alice)["your_seat"] >= 0 && get(client, match_path, alice)["kind"] == "ranked");
        post(client, match_path + "/forfeit", bob, json::object());  // on la termine
        json ranked_end = get(client, match_path, alice);
        std::vector<int> ranked_changes = ranked_end["elo_changes"];
        assert(ranked_changes[0] > 0 && ranked_changes[1] < 0);
        json me = get(client, "/me", alice);
        assert(me["elo"] == 1000 + ranked_changes[0] && me["season_elo"] == 1000 && me["rank"] == 1);
        json board = get(client, "/leaderboard", "");
        assert(board["players"].size() == 2 && board["players"][0]["pseudo"] == "Alice"
               && board["players"][0]["games"] == 1);
    }

    // --- File « Saison » : seul l'Elo de saison change ; classement de la
    //     saison à partir de SEASON_MIN_GAMES parties
    int global_alice = get(client, "/me", alice)["elo"];
    {
        json first = queue_game("season");
        std::vector<int> season_changes = first["elo_changes"];
        assert(first["kind"] == "season" && season_changes[0] > 0 && season_changes[1] < 0);
        json me = get(client, "/me", alice);
        assert(me["elo"] == global_alice && me["season_elo"] == 1000 + season_changes[0]);
        assert(me["season_games"] == 1 && me["season_rank"] == 0);  // pas encore 10 parties
        assert(get(client, "/leaderboard", "")["season_players"].empty());
        // Gagnants alternés (sinon l'écart d'Elo empêche de se retrouver) ;
        // Alice finit devant (6 victoires sur 10)
        for (int i = 1; i < SEASON_MIN_GAMES; i++) {
            queue_game("season", i % 2 == 1);
        }
        me = get(client, "/me", alice);
        assert(me["season_games"] == SEASON_MIN_GAMES && me["season_rank"] == 1 && me["elo"] == global_alice);
        json board = get(client, "/leaderboard", "");
        assert(board["season_players"].size() == 2 && board["season_players"][0]["pseudo"] == "Alice"
               && board["season_players"][0]["elo"] == me["season_elo"]);
    }

    // --- Saisons : fin de saison (ici par le bot ; sinon automatique au
    //     calendrier), badges, Elo de saison remis à 1000, Elo global intact
    {
        assert(get(client, "/me", alice)["season"] == 1);
        int alice_season_elo = get(client, "/me", alice)["season_elo"];
        httplib::Headers season_bot = {{"X-Bot-Key", "cle-de-test-du-bot"}};
        auto ended = client.Post("/bot/season/end", season_bot, "{}", "application/json");
        assert(ended && ended->status == 200);
        json result = json::parse(ended->body);
        assert(result["ended"] == 1 && result["season"] == 2 && result["top"].size() == 2);
        assert(result["top"][0]["pseudo"] == "Alice" && result["top"][0]["elo"] == alice_season_elo);
        assert(result["ends_at"].get<long long>() > static_cast<long long>(std::time(nullptr)));
        json me = get(client, "/me", alice);
        assert(me["season"] == 2 && me["elo"] == global_alice && me["season_elo"] == 1000 && me["season_games"] == 0);
        assert(!me["badges"].empty() && me["badges"][0]["season"] == 1 && me["badges"][0]["rank"] == 1);
        assert(get(client, "/leaderboard", "")["season_players"].empty());
        // Page du site : classement de la saison puis classement global
        auto page = client.Get("/leaderboard", {{"Accept", "text/html"}});
        assert(page && page->body.find("Season 2") != std::string::npos
               && page->body.find("Global ranking") != std::string::npos
               && page->body.find("Alice") != std::string::npos);
        auto page_fr = client.Get("/classement?lang=fr");
        assert(page_fr && page_fr->body.find("Classement global") != std::string::npos
               && page_fr->body.find("1er ") != std::string::npos);  // « se termine le 1er ... »
        // Le bot reçoit l'événement « season_end » pour l'annoncer
        auto events = client.Get("/bot/events?since=0", season_bot);
        bool announced = false;
        json event_list = json::parse(events->body)["events"];
        for (const json& event : event_list) {
            announced = announced || (event.value("type", std::string()) == "season_end" && event["ended"] == 1);
        }
        assert(announced);
        auto refused_season = client.Post("/bot/season/end", "{}", "application/json");
        assert(refused_season && refused_season->status == 403);
        // Une partie classée de plus (la dernière de l'historique, annulée plus bas)
        queue_game("ranked");
    }

    // --- Passe de saison par les routes : état, objets portés, réactions du chat
    {
        json pass = get(client, "/me/pass", alice);
        assert(pass["tiers"] == PASS_TIERS && pass["xp_per_tier"] == PASS_XP_PER_TIER
               && pass["challenges"].size() == PASS_CHALLENGES_PER_WEEK && pass["xp"].get<int>() > 0);
        assert(pass["tier"] == pass_tier(pass["xp"].get<int>()));
        get(client, "/me/pass", "", 401);
        post(client, "/me/equip", alice, {{"kind", "title"}, {"code", "s1.title.4"}}, 400);  // pas à elle
        post(client, "/me/equip", alice, {{"kind", "hat"}}, 400);
        post(client, "/me/equip", alice, {{"kind", 3}}, 400);
        post(client, "/me/equip", alice, {{"kind", "title"}});  // retour à l'apparence par défaut
        post(client, path + "/chat", alice, {{"reaction_code", "s1.reaction.4"}}, 400);  // réaction pas à elle
        post(client, path + "/chat", alice, {{"reaction_code", 12}}, 400);
        // Un objet visible gagné : porté, il apparaît dans /me et chez les autres
        for (const json& code : pass["owned"]) {
            Cosmetic cosmetic;
            assert(find_cosmetic(code.get<std::string>(), cosmetic));
            if (cosmetic.kind == CosmeticKind::Title || cosmetic.kind == CosmeticKind::Frame
                || cosmetic.kind == CosmeticKind::Avatar) {
                std::string kind = kind_code(cosmetic.kind);
                post(client, "/me/equip", alice, {{"kind", kind}, {"code", code}});
                assert(get(client, "/me", alice)["look"][kind] == code);
                assert(get(client, "/me/pass", alice)["equipped"][kind] == code);
                break;
            }
        }
    }

    // --- Discord : présence, proposition du bot, salon lié au vocal
    httplib::Headers bot = {{"X-Bot-Key", "cle-de-test-du-bot"}};
    httplib::Headers bad_bot = {{"X-Bot-Key", "mauvaise-cle-du-bot"}};
    auto refused = client.Get("/bot/presence?discord_id=123456", bad_bot);
    assert(refused && refused->status == 403);
    auto unknown = client.Get("/bot/presence?discord_id=123456", bot);
    assert(unknown && json::parse(unknown->body)["linked"] == false);

    std::string carol = login(client, "123456", "cccccccccccccccccccccccc", "discord");
    post(client, "/me/pseudo", carol, {{"pseudo", "Carole"}});
    json first_notes = get(client, "/me/notifications", carol);  // présence, sans attendre
    long last_note = first_notes["last"];
    auto presence = client.Get("/bot/presence?discord_id=123456", bot);
    json presence_body = json::parse(presence->body);
    assert(presence_body["linked"] == true && presence_body["online"] == true && presence_body["pseudo"] == "Carole");

    auto offer = client.Post("/bot/offer", bot,
                             json({{"discord_id", "123456"}, {"voice_channel", "987654321"}, {"channel_name", "Partie de Carole"}}).dump(),
                             "application/json");
    assert(offer && json::parse(offer->body)["offered"] == true);
    json notes = get(client, "/me/notifications?since=" + std::to_string(last_note), carol);
    assert(notes["notifications"].size() == 1);
    assert(notes["notifications"][0]["type"] == "voice_offer");
    assert(notes["notifications"][0]["voice_channel"] == "987654321");

    post(client, "/lobbies", carol, {{"mode", "classique"}, {"seats", 3}, {"voice_channel", "abc"}}, 400);
    std::string voice_code = post(client, "/lobbies", carol,
                                  {{"mode", "classique"}, {"seats", 3}, {"voice_channel", "987654321"}})["code"];
    auto events = client.Get("/bot/events?since=0", bot);
    json events_body = json::parse(events->body);
    assert(!events_body["events"].empty());
    json last_event = events_body["events"].back();
    assert(last_event["code"] == voice_code && last_event["voice_channel"] == "987654321");
    assert(last_event["seats"] == 3 && last_event["players"] == 1 && last_event["closed"] == false);
    post(client, "/lobbies/" + voice_code + "/leave", carol, json::object());
    events = client.Get("/bot/events?since=" + std::to_string(events_body["last"].get<long>()), bot);
    assert(json::parse(events->body)["events"].back()["closed"] == true);
    assert(get(client, "/config", "")["discord_app_id"] == "");

    // --- Modération (commandes du bot)
    {
        auto bot_get = [&](const std::string& path_query) {
            auto result = client.Get(path_query, bot);
            assert(result && result->status == 200);
            return json::parse(result->body);
        };
        auto bot_post = [&](const std::string& route, const json& body, int expected = 200) {
            auto result = client.Post(route, bot, body.dump(), "application/json");
            assert(result && result->status == expected);
            return json::parse(result->body, nullptr, false);
        };
        assert(client.Get("/bot/profile?pseudo=alice", bad_bot)->status == 403);
        json profile = bot_get("/bot/profile?pseudo=ALICE");  // sans casse
        assert(profile["found"] == true && profile["pseudo"] == "Alice" && profile["rank"].get<int>() >= 1);
        assert(bot_get("/bot/profile?pseudo=personne")["found"] == false);
        assert(bot_get("/bot/profile?discord_id=123456")["pseudo"] == "Carole");

        // Historique : les dernières parties d'Alice, avec les pseudos des joueurs
        json history = bot_get("/bot/history?pseudo=Alice");
        assert(history["games_list"].size() >= 4);
        json last_game = history["games_list"][0];
        assert(last_game["players"].size() == 2);
        int elo_before_cancel = bot_get("/bot/profile?pseudo=Alice")["elo"];
        int change = last_game["elo_change"];
        int last_id = last_game["id"];

        // M1 : une action de modération sans identité du modérateur (actor) est refusée
        assert(bot_post("/bot/cancel-game", {{"game_id", last_id}}, 400)
                   .value("error", std::string())
                   .find("moderator") != std::string::npos);
        // Annuler la dernière partie rend l'Elo ; une seconde fois : refusé
        bot_post("/bot/cancel-game", {{"game_id", last_id}, {"actor", "777"}});
        assert(bot_get("/bot/profile?pseudo=Alice")["elo"] == elo_before_cancel - change);
        assert(bot_get("/bot/history?pseudo=Alice")["games_list"][0]["cancelled"] == true);
        bot_post("/bot/cancel-game", {{"game_id", last_id}, {"actor", "777"}}, 400);
        bot_post("/bot/cancel-game", {{"game_id", 999999}, {"actor", "777"}}, 400);

        // Suspension : sessions fermées, reconnexion refusée, absent du classement
        bot_post("/bot/ban", {{"pseudo", "Bébert"}, {"reason", "multi-comptes"}, {"days", 7}, {"actor", "777"}});
        get(client, "/me", bob, 401);
        auto page = client.Get("/auth/dev/start?login=bbbbbbbbbbbbbbbbbbbbbbb2&name=bob");
        assert(page && page->status == 200);
        json refused_login = get(client, "/auth/poll?login=bbbbbbbbbbbbbbbbbbbbbbb2", "");
        assert(refused_login["status"] == "error");
        assert(refused_login["error"].get<std::string>().find("suspended") != std::string::npos);
        for (const json& player : get(client, "/leaderboard", "")["players"]) {
            assert(player["pseudo"] != "Bébert");
        }
        assert(bot_get("/bot/profile?pseudo=Bébert")["banned"] == true);
        bot_post("/bot/ban", {{"pseudo", "Bébert"}, {"days", -1}, {"actor", "777"}}, 400);
        bot_post("/bot/ban", {{"pseudo", "personne"}, {"days", 1}, {"actor", "777"}}, 400);
        bot_post("/bot/unban", {{"pseudo", "Bébert"}, {"actor", "777"}});
        assert(bot_get("/bot/profile?pseudo=Bébert")["banned"] == false);
        bob = login(client, "bob", "bbbbbbbbbbbbbbbbbbbbbbb3");
        assert(get(client, "/me", bob)["pseudo"] == "Bébert");

        // Suppression du compte : le pseudo est libéré, l'historique reste
        bot_post("/bot/delete-account", {{"discord_id", "123456"}, {"actor", "777"}});
        get(client, "/me", carol, 401);
        assert(bot_get("/bot/profile?pseudo=Carole")["found"] == false);
        assert(bot_get("/bot/profile?discord_id=123456")["found"] == false);
    }

    // --- v4 : connexions liées (Discord + Google), administration (bot /dev et panel)
    {
        httplib::Headers bot = {{"X-Bot-Key", "cle-de-test-du-bot"}};
        auto admin = [&](json body, int expected = 200) {
            if (!body.contains("admin_discord_id")) {
                body["admin_discord_id"] = "777";
            }
            auto result = client.Post("/bot/admin", bot, body.dump(), "application/json");
            assert(result);
            if (result->status != expected) {
                std::cerr << "/bot/admin : " << result->status << " " << result->body << "\n";
            }
            assert(result->status == expected);
            return json::parse(result->body, nullptr, false);
        };

        // Lier Google au compte d'Alice : se connecter avec Google ouvre ensuite le même compte
        json me = get(client, "/me", alice);
        std::string link_id = post(client, "/me/link", alice, {{"provider", "google"}})["login"];
        assert(client.Get("/auth/dev/start?login=" + link_id + "&name=g-alice&as=google")->status == 200);
        json linked = get(client, "/auth/poll?login=" + link_id, "");
        assert(linked["status"] == "done" && linked["linked"] == "google" && !linked.contains("token"));
        json providers = get(client, "/me", alice)["providers"];
        assert(std::find(providers.begin(), providers.end(), "google") != providers.end());
        std::string alice_google = login(client, "g-alice", "gggggggggggggggggggggggg", "google");
        assert(get(client, "/me", alice_google)["id"] == me["id"]);
        // Ce compte Google est déjà pris : Bob ne peut pas le lier ; fournisseur inconnu refusé
        std::string taken = post(client, "/me/link", bob, {{"provider", "google"}})["login"];
        client.Get("/auth/dev/start?login=" + taken + "&name=g-alice&as=google");
        json refused = get(client, "/auth/poll?login=" + taken, "");
        assert(refused["status"] == "error" && refused["error"].get<std::string>().find("already used") != std::string::npos);
        post(client, "/me/link", alice, {{"provider", "twitter"}}, 400);

        // Commandes /dev : réservées aux administrateurs
        admin({{"admin_discord_id", "999"}, {"action", "status"}}, 403);
        assert(client.Post("/bot/admin", json({{"admin_discord_id", "777"}}).dump(), "application/json")->status == 403);
        json status = admin({{"action", "status"}});
        assert(status["version"] == SPLENDOR_VERSION && status["accounts"].get<int>() >= 2);
        assert(status["signups_closed"] == false && status["games_paused"] == false);

        // Inscriptions fermées : nouveau compte refusé, ancien compte accepté
        admin({{"action", "signups"}, {"value", "closed"}});
        client.Get("/auth/dev/start?login=nnnnnnnnnnnnnnnnnnnnnnnn&name=nouveau");
        json closed = get(client, "/auth/poll?login=nnnnnnnnnnnnnnnnnnnnnnnn", "");
        assert(closed["status"] == "error" && closed["error"].get<std::string>().find("closed") != std::string::npos);
        alice = login(client, "alice", "aaaaaaaaaaaaaaaaaaaaaaa9");
        admin({{"action", "signups"}, {"value", "open"}});
        admin({{"action", "signups"}, {"value", "maybe"}}, 400);

        // Nouvelles parties suspendues (salons, recherche) ; les parties en cours continuent
        admin({{"action", "games"}, {"value", "paused"}});
        post(client, "/lobbies", alice, {{"mode", "rapide"}, {"seats", 2}}, 503);
        post(client, "/matchmaking/join", alice, {{"mode", "rapide"}}, 503);
        admin({{"action", "games"}, {"value", "on"}});

        // Annonce : dans /config, /me et envoyée aux joueurs connectés
        admin({{"action", "announce"}, {"text", "Maintenance à 20h <b>"}});
        assert(get(client, "/config", "")["announcement"] == "Maintenance à 20h <b>");
        assert(get(client, "/me", alice)["announcement"] == "Maintenance à 20h <b>");
        bool announced = false;
        json notifications = get(client, "/me/notifications?since=0", alice);
        for (const json& notification : notifications["notifications"]) {
            announced = announced || notification["type"] == "announcement";
        }
        if (!announced) { std::cerr << events->status << " " << events->body << "\n"; }
        assert(announced);

        // Gestion d'un compte
        admin({{"action", "elo"}, {"username", "Alice"}, {"value", "1234"}});
        assert(get(client, "/me", alice)["elo"] == 1234);
        admin({{"action", "elo"}, {"username", "Alice"}, {"value", "abc"}}, 400);
        admin({{"action", "elo"}, {"username", "personne"}, {"value", "1000"}}, 400);
        admin({{"action", "badge"}, {"username", "Alice"}, {"season", "3"}, {"rank", "2"}});
        auto has_badge = [&]() {
            json badges = get(client, "/me", alice)["badges"];
            return std::find(badges.begin(), badges.end(), json({{"season", 3}, {"rank", 2}})) != badges.end();
        };
        assert(has_badge());
        admin({{"action", "badge"}, {"username", "Alice"}, {"season", "3"}, {"rank", "11"}}, 400);
        admin({{"action", "unbadge"}, {"username", "Alice"}, {"season", "3"}});
        assert(!has_badge());
        admin({{"action", "rename"}, {"username", "Alice"}, {"value", "Alicia"}});
        assert(get(client, "/me", alice)["pseudo"] == "Alicia");
        admin({{"action", "rename"}, {"username", "Alicia"}, {"value", "Bébert"}}, 400);  // déjà pris
        admin({{"action", "logout"}, {"username", "Alicia"}});
        get(client, "/me", alice, 401);
        get(client, "/me", alice_google, 401);
        alice = login(client, "alice", "aaaaaaaaaaaaaaaaaaaaaa10");
        admin({{"action", "delete"}, {"username", "Alicia"}}, 400);   // confirmation manquante

        // Partie bloquée terminée par un administrateur : plus de partie, pas d'Elo
        std::string code = post(client, "/lobbies", alice, {{"mode", "rapide"}, {"seats", 2}})["code"];
        post(client, "/lobbies/" + code + "/join", bob, json::object());
        int stuck = post(client, "/lobbies/" + code + "/start", alice, json::object())["game_id"];
        int elo_before = get(client, "/me", alice)["elo"];
        admin({{"action", "end_game"}, {"game", std::to_string(stuck)}});
        get(client, "/games/" + std::to_string(stuck), alice, 404);
        assert(get(client, "/me", alice)["elo"] == elo_before);
        admin({{"action", "end_game"}, {"game", std::to_string(stuck)}}, 400);

        // Version minimale changée sans redémarrer
        admin({{"action", "min_version"}, {"value", "99.0.0"}});
        assert(client.Get("/config")->status == 426);
        admin({{"action", "min_version"}, {"value", "4.x"}}, 400);
        admin({{"action", "min_version"}, {"value", ""}});
        assert(client.Get("/config")->status == 200);

        // Signalement venu du bot, visible et traité dans le panel
        assert(client.Post("/bot/report", bot, json({{"reporter", "Témoin (42)"}, {"pseudo", "Bébert"},
                                                     {"reason", "Triche <i>évidente</i>"}}).dump(),
                           "application/json")->status == 200);
        assert(client.Post("/bot/report", json({{"pseudo", "x"}, {"reason", "y"}}).dump(), "application/json")->status == 403);

        // Panel web : connexion de test (SPLENDOR_DEV_LOGIN), cookie, jeton anti-CSRF
        httplib::Client web("127.0.0.1", PORT);
        auto entry = web.Get("/panel-admin");
        assert(entry && entry->status == 200 && entry->body.find("Admin log") == std::string::npos);
        assert(entry->get_header_value("X-Robots-Tag") == "noindex, nofollow");
        assert(web.Get("/panel-admin/dev-login?id=999")->status == 403);
        auto signed_in = web.Get("/panel-admin/dev-login?id=777");
        assert(signed_in && signed_in->status == 303);
        std::string cookie = signed_in->get_header_value("Set-Cookie");
        assert(cookie.find("HttpOnly") != std::string::npos && cookie.find("SameSite=Strict") != std::string::npos);
        cookie = cookie.substr(0, cookie.find(';'));
        httplib::Headers with_cookie = {{"Cookie", cookie}};
        auto dashboard = web.Get("/panel-admin", with_cookie);
        assert(dashboard && dashboard->status == 200 && dashboard->body.find("Admin log") != std::string::npos);
        assert(dashboard->body.find("<b>") == std::string::npos);   // texte échappé
        assert(dashboard->body.find("Maintenance à 20h &lt;b&gt;") != std::string::npos);
        assert(dashboard->body.find("Games per day") != std::string::npos);
        assert(dashboard->body.find("Triche &lt;i&gt;évidente&lt;/i&gt;") != std::string::npos);
        assert(dashboard->body.find("Mark handled") != std::string::npos);
        auto search = web.Get("/panel-admin?q=alic", with_cookie);
        assert(search && search->body.find("Alicia") != std::string::npos);
        std::string csrf_key = "name=\"csrf\" value=\"";
        size_t at = dashboard->body.find(csrf_key) + csrf_key.size();
        std::string csrf = dashboard->body.substr(at, dashboard->body.find('"', at) - at);
        std::string alicia = std::to_string(me["id"].get<int>());
        assert(web.Get("/panel-admin/account/" + alicia, with_cookie)->body.find("Alicia") != std::string::npos);
        httplib::Params action = {{"action", "elo"}, {"account_id", alicia}, {"value", "1500"},
                                  {"back", "/panel-admin/account/" + alicia}};
        assert(web.Post("/panel-admin/action", with_cookie, action)->status == 403);         // sans jeton
        assert(web.Post("/panel-admin/action", action)->status == 403);                      // sans cookie
        action.emplace("csrf", csrf);
        auto applied = web.Post("/panel-admin/action", with_cookie, action);
        assert(applied && applied->status == 303 && applied->get_header_value("Location") == "/panel-admin/account/" + alicia);
        assert(get(client, "/me", alice)["elo"] == 1500);
        assert(web.Get("/panel-admin/account/" + alicia, with_cookie)->body.find("Done: Elo of Alicia") != std::string::npos);
        httplib::Params evil = {{"csrf", csrf}, {"action", "status"}, {"back", "https://evil.example/"}};
        assert(web.Post("/panel-admin/action", with_cookie, evil)->get_header_value("Location") == "/panel-admin");
        httplib::Params handled = {{"csrf", csrf}, {"action", "handle_report"}, {"report", "1"}, {"back", "/panel-admin"}};
        web.Post("/panel-admin/action", with_cookie, handled);
        assert(web.Get("/panel-admin", with_cookie)->body.find("Mark handled") == std::string::npos);
        // Les actions sont dans le journal
        assert(web.Get("/panel-admin", with_cookie)->body.find("Elo of Alicia: 1234 -&gt; 1500") != std::string::npos);
        web.Post("/panel-admin/logout", with_cookie, httplib::Params{{"csrf", csrf}});
        assert(web.Get("/panel-admin", with_cookie)->body.find("Admin log") == std::string::npos);
        admin({{"action", "announce"}, {"text", ""}});
        assert(get(client, "/config", "")["announcement"] == "");
    }

    // Déconnexion
    post(client, "/auth/logout", alice, json::object());
    get(client, "/me", alice, 401);

    server.stop();
    thread.join();
    std::remove("tests/test_server.db");
    std::remove("tests/test_server.db-wal");
    std::remove("tests/test_server.db-shm");
    std::filesystem::remove_all("tests/web_test");
    std::cout << "Serveur : tous les tests passent (" << moves << " coups joués en ligne).\n";
    return 0;
}
