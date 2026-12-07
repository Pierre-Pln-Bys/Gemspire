// Connexion unique Epsilon Forge (service epsilon-auth, https://account.epsilon-forge.fr) :
// vérification des jetons signés EdDSA (Ed25519, format JWS compact) avec la clé publique du service.
#ifndef SPLENDOR_SERVER_EPSILON_HPP
#define SPLENDOR_SERVER_EPSILON_HPP

#include <string>

#include "json.hpp"

namespace epsilon {

// Vérifie signature, émetteur, destinataire et dates (marge de 5 s). Renvoie "" et remplit `claims`,
// ou l'erreur (en anglais, comme les autres messages du serveur).
std::string verify_token(const std::string& token, const std::string& public_key_pem, const std::string& issuer,
                         const std::string& audience, long long now, nlohmann::json& claims);

// Décodage base64url (sans remplissage) ; false si un caractère est invalide.
bool base64url_decode(const std::string& in, std::string& out);

}  // namespace epsilon

#endif
