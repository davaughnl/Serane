// Private key material never goes to a model.
#pragma once

#include <string>

namespace ax {

// `text` with the base64 of any private key in it replaced, line by line, so line numbers and JSON quoting survive.
// Takes plain text or a serialized request. A key is recognized by its PEM or OpenSSH lines, or by the key file
// named in front of a line, as grep prints it. A key that has been re-encoded or cut up is not recognized.
std::string without_private_keys(std::string text);

}  // namespace ax
