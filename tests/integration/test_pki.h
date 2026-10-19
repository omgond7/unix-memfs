#pragma once
// In-process certificate authority for TLS tests: builds exactly the certificates a scenario
// needs (valid, expired, not-yet-valid, wrong name, wrong CA, self-signed), with the
// validity windows set relative to now, so tests are deterministic and never rot.
// Uses only OpenSSL 1.1.1+/3.x APIs that are not deprecated.
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/stat.h>

#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace minifs_test {

struct IssuedCert {
    std::string cert_path;
    std::string key_path;
};

constexpr long kHour = 3600;
constexpr long kDay = 24 * kHour;
constexpr long kTenYears = 3650 * kDay;

class CertAuthority {
public:
    // `dir` must exist. The CA certificate is written to <dir>/<stem>.pem.
    CertAuthority(const std::string& dir, const std::string& stem, const std::string& common_name,
                  long not_before = -kHour, long not_after = kTenYears)
        : dir_(dir), stem_(stem) {
        key_ = new_key();
        cert_ = X509_new();
        fill_common(cert_, common_name, not_before, not_after);
        X509_set_issuer_name(cert_, X509_get_subject_name(cert_));   // self-signed root
        X509_set_pubkey(cert_, key_);
        add_ext(cert_, cert_, NID_basic_constraints, "critical,CA:TRUE,pathlen:1");
        add_ext(cert_, cert_, NID_key_usage, "critical,keyCertSign,cRLSign");
        add_ext(cert_, cert_, NID_subject_key_identifier, "hash");
        if (!X509_sign(cert_, key_, EVP_sha256())) throw std::runtime_error("cannot sign CA");
        cert_path_ = dir + "/" + stem + ".pem";
        write_file(cert_path_, pem(cert_), 0644);
    }
    ~CertAuthority() {
        X509_free(cert_);
        EVP_PKEY_free(key_);
    }
    CertAuthority(const CertAuthority&) = delete;
    CertAuthority& operator=(const CertAuthority&) = delete;

    const std::string& cert_path() const { return cert_path_; }

    // A leaf certificate signed by this CA. `usage`: "server", "client" or "both".
    IssuedCert issue(const std::string& file_stem, const std::string& common_name,
                     const std::vector<std::string>& san_dns = {}, const std::vector<std::string>& san_ips = {},
                     const std::string& usage = "both", long not_before = -kHour, long not_after = kDay * 365) {
        return make_leaf(file_stem, common_name, san_dns, san_ips, usage, not_before, not_after, cert_, key_);
    }

    // A leaf that signed itself: not issued by any CA.
    static IssuedCert self_signed(const std::string& dir, const std::string& file_stem, const std::string& common_name,
                                  const std::vector<std::string>& san_dns = {}, const std::vector<std::string>& san_ips = {}) {
        return make_leaf_in(dir, file_stem, common_name, san_dns, san_ips, "both", -kHour, kDay * 365, nullptr, nullptr);
    }

private:
    static EVP_PKEY* new_key() {
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        EVP_PKEY* key = nullptr;
        if (!ctx || EVP_PKEY_keygen_init(ctx) <= 0 || EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) <= 0 ||
            EVP_PKEY_keygen(ctx, &key) <= 0) {
            EVP_PKEY_CTX_free(ctx);
            throw std::runtime_error("EC key generation failed");
        }
        EVP_PKEY_CTX_free(ctx);
        return key;
    }

    static void fill_common(X509* x, const std::string& cn, long not_before, long not_after) {
        X509_set_version(x, 2);
        unsigned char serial[8];
        RAND_bytes(serial, sizeof(serial));
        serial[0] &= 0x7F;
        BIGNUM* bn = BN_bin2bn(serial, sizeof(serial), nullptr);
        BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x));
        BN_free(bn);
        X509_gmtime_adj(X509_getm_notBefore(x), not_before);
        X509_gmtime_adj(X509_getm_notAfter(x), not_after);
        X509_NAME* name = X509_get_subject_name(x);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8, reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
    }

    static void add_ext(X509* subject, X509* issuer, int nid, const std::string& value) {
        X509V3_CTX ctx;
        X509V3_set_ctx_nodb(&ctx);
        X509V3_set_ctx(&ctx, issuer, subject, nullptr, nullptr, 0);
        X509_EXTENSION* ex = X509V3_EXT_conf_nid(nullptr, &ctx, nid, const_cast<char*>(value.c_str()));
        if (!ex) throw std::runtime_error("bad extension " + value);
        X509_add_ext(subject, ex, -1);
        X509_EXTENSION_free(ex);
    }

    static std::string pem(X509* x) {
        BIO* bio = BIO_new(BIO_s_mem());
        PEM_write_bio_X509(bio, x);
        return take(bio);
    }
    static std::string pem(EVP_PKEY* k) {
        BIO* bio = BIO_new(BIO_s_mem());
        PEM_write_bio_PrivateKey(bio, k, nullptr, nullptr, 0, nullptr, nullptr);
        return take(bio);
    }
    static std::string take(BIO* bio) {
        char* data = nullptr;
        const long n = BIO_get_mem_data(bio, &data);
        std::string s(data, static_cast<size_t>(n));
        BIO_free(bio);
        return s;
    }
    static void write_file(const std::string& path, const std::string& content, mode_t mode) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f << content;
        f.close();
        ::chmod(path.c_str(), mode);
    }

    static IssuedCert make_leaf_in(const std::string& dir, const std::string& stem, const std::string& cn,
                                   const std::vector<std::string>& dns, const std::vector<std::string>& ips,
                                   const std::string& usage, long not_before, long not_after, X509* issuer,
                                   EVP_PKEY* issuer_key) {
        EVP_PKEY* key = new_key();
        X509* x = X509_new();
        fill_common(x, cn, not_before, not_after);
        X509_set_pubkey(x, key);
        X509_set_issuer_name(x, issuer ? X509_get_subject_name(issuer) : X509_get_subject_name(x));
        add_ext(x, issuer ? issuer : x, NID_basic_constraints, "critical,CA:FALSE");
        add_ext(x, issuer ? issuer : x, NID_key_usage, "critical,digitalSignature");
        std::string eku;
        if (usage == "server" || usage == "both") eku += "serverAuth";
        if (usage == "client" || usage == "both") eku += std::string(eku.empty() ? "" : ",") + "clientAuth";
        add_ext(x, issuer ? issuer : x, NID_ext_key_usage, eku);
        std::string san;
        for (const auto& d : dns) san += std::string(san.empty() ? "" : ",") + "DNS:" + d;
        for (const auto& i : ips) san += std::string(san.empty() ? "" : ",") + "IP:" + i;
        if (!san.empty()) add_ext(x, issuer ? issuer : x, NID_subject_alt_name, san);
        if (!X509_sign(x, issuer_key ? issuer_key : key, EVP_sha256())) throw std::runtime_error("cannot sign leaf");

        IssuedCert out{dir + "/" + stem + ".crt", dir + "/" + stem + ".key"};
        write_file(out.cert_path, pem(x), 0644);
        write_file(out.key_path, pem(key), 0600);
        X509_free(x);
        EVP_PKEY_free(key);
        return out;
    }

    IssuedCert make_leaf(const std::string& stem, const std::string& cn, const std::vector<std::string>& dns,
                         const std::vector<std::string>& ips, const std::string& usage, long nb, long na, X509* issuer,
                         EVP_PKEY* issuer_key) {
        return make_leaf_in(dir_, stem, cn, dns, ips, usage, nb, na, issuer, issuer_key);
    }

    std::string dir_, stem_, cert_path_;
    EVP_PKEY* key_ = nullptr;
    X509* cert_ = nullptr;
};

}  // namespace minifs_test
