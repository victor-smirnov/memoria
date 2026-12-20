// The port (docs/sql-fts-extensions-design.md, FTS2): the files of
// PostgreSQL's share/tsearch_data built in: Snowball's stop word lists
// (PostgreSQL 19.0's src/backend/snowball/stopwords, BSD; NOTICE) and, FTS3b,
// the dictionaries' samples (src/backend/tsearch/dicts).

#include "pg_port.hpp"

#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace memoria::sql::pg_port {

namespace {

constexpr unsigned char danish_stop[] = {
#embed "pg_port/snowball/stopwords/danish.stop"
};
constexpr unsigned char dutch_stop[] = {
#embed "pg_port/snowball/stopwords/dutch.stop"
};
constexpr unsigned char english_stop[] = {
#embed "pg_port/snowball/stopwords/english.stop"
};
constexpr unsigned char finnish_stop[] = {
#embed "pg_port/snowball/stopwords/finnish.stop"
};
constexpr unsigned char french_stop[] = {
#embed "pg_port/snowball/stopwords/french.stop"
};
constexpr unsigned char german_stop[] = {
#embed "pg_port/snowball/stopwords/german.stop"
};
constexpr unsigned char hungarian_stop[] = {
#embed "pg_port/snowball/stopwords/hungarian.stop"
};
constexpr unsigned char italian_stop[] = {
#embed "pg_port/snowball/stopwords/italian.stop"
};
constexpr unsigned char nepali_stop[] = {
#embed "pg_port/snowball/stopwords/nepali.stop"
};
constexpr unsigned char norwegian_stop[] = {
#embed "pg_port/snowball/stopwords/norwegian.stop"
};
constexpr unsigned char portuguese_stop[] = {
#embed "pg_port/snowball/stopwords/portuguese.stop"
};
constexpr unsigned char russian_stop[] = {
#embed "pg_port/snowball/stopwords/russian.stop"
};
constexpr unsigned char spanish_stop[] = {
#embed "pg_port/snowball/stopwords/spanish.stop"
};
constexpr unsigned char swedish_stop[] = {
#embed "pg_port/snowball/stopwords/swedish.stop"
};
constexpr unsigned char turkish_stop[] = {
#embed "pg_port/snowball/stopwords/turkish.stop"
};

// FTS3b: the samples PostgreSQL installs (src/backend/tsearch/dicts), its
// regression tests' files.
constexpr unsigned char hunspell_sample_affix[] = {
#embed "pg_port/tsearch_data/hunspell_sample.affix"
};
constexpr unsigned char hunspell_sample_long_affix[] = {
#embed "pg_port/tsearch_data/hunspell_sample_long.affix"
};
constexpr unsigned char hunspell_sample_long_dict[] = {
#embed "pg_port/tsearch_data/hunspell_sample_long.dict"
};
constexpr unsigned char hunspell_sample_num_affix[] = {
#embed "pg_port/tsearch_data/hunspell_sample_num.affix"
};
constexpr unsigned char hunspell_sample_num_dict[] = {
#embed "pg_port/tsearch_data/hunspell_sample_num.dict"
};
constexpr unsigned char ispell_sample_affix[] = {
#embed "pg_port/tsearch_data/ispell_sample.affix"
};
constexpr unsigned char ispell_sample_dict[] = {
#embed "pg_port/tsearch_data/ispell_sample.dict"
};
constexpr unsigned char synonym_sample_syn[] = {
#embed "pg_port/tsearch_data/synonym_sample.syn"
};
constexpr unsigned char thesaurus_sample_ths[] = {
#embed "pg_port/tsearch_data/thesaurus_sample.ths"
};

const std::array files{
    std::pair<std::string_view, std::string_view>{"danish.stop", std::string_view(reinterpret_cast<const char*>(danish_stop), sizeof danish_stop)},
    std::pair<std::string_view, std::string_view>{"dutch.stop", std::string_view(reinterpret_cast<const char*>(dutch_stop), sizeof dutch_stop)},
    std::pair<std::string_view, std::string_view>{"english.stop", std::string_view(reinterpret_cast<const char*>(english_stop), sizeof english_stop)},
    std::pair<std::string_view, std::string_view>{"finnish.stop", std::string_view(reinterpret_cast<const char*>(finnish_stop), sizeof finnish_stop)},
    std::pair<std::string_view, std::string_view>{"french.stop", std::string_view(reinterpret_cast<const char*>(french_stop), sizeof french_stop)},
    std::pair<std::string_view, std::string_view>{"german.stop", std::string_view(reinterpret_cast<const char*>(german_stop), sizeof german_stop)},
    std::pair<std::string_view, std::string_view>{"hungarian.stop", std::string_view(reinterpret_cast<const char*>(hungarian_stop), sizeof hungarian_stop)},
    std::pair<std::string_view, std::string_view>{"italian.stop", std::string_view(reinterpret_cast<const char*>(italian_stop), sizeof italian_stop)},
    std::pair<std::string_view, std::string_view>{"nepali.stop", std::string_view(reinterpret_cast<const char*>(nepali_stop), sizeof nepali_stop)},
    std::pair<std::string_view, std::string_view>{"norwegian.stop", std::string_view(reinterpret_cast<const char*>(norwegian_stop), sizeof norwegian_stop)},
    std::pair<std::string_view, std::string_view>{"portuguese.stop", std::string_view(reinterpret_cast<const char*>(portuguese_stop), sizeof portuguese_stop)},
    std::pair<std::string_view, std::string_view>{"russian.stop", std::string_view(reinterpret_cast<const char*>(russian_stop), sizeof russian_stop)},
    std::pair<std::string_view, std::string_view>{"spanish.stop", std::string_view(reinterpret_cast<const char*>(spanish_stop), sizeof spanish_stop)},
    std::pair<std::string_view, std::string_view>{"swedish.stop", std::string_view(reinterpret_cast<const char*>(swedish_stop), sizeof swedish_stop)},
    std::pair<std::string_view, std::string_view>{"turkish.stop", std::string_view(reinterpret_cast<const char*>(turkish_stop), sizeof turkish_stop)},
    std::pair<std::string_view, std::string_view>{"hunspell_sample.affix", std::string_view(reinterpret_cast<const char*>(hunspell_sample_affix), sizeof hunspell_sample_affix)},
    std::pair<std::string_view, std::string_view>{"hunspell_sample_long.affix", std::string_view(reinterpret_cast<const char*>(hunspell_sample_long_affix), sizeof hunspell_sample_long_affix)},
    std::pair<std::string_view, std::string_view>{"hunspell_sample_long.dict", std::string_view(reinterpret_cast<const char*>(hunspell_sample_long_dict), sizeof hunspell_sample_long_dict)},
    std::pair<std::string_view, std::string_view>{"hunspell_sample_num.affix", std::string_view(reinterpret_cast<const char*>(hunspell_sample_num_affix), sizeof hunspell_sample_num_affix)},
    std::pair<std::string_view, std::string_view>{"hunspell_sample_num.dict", std::string_view(reinterpret_cast<const char*>(hunspell_sample_num_dict), sizeof hunspell_sample_num_dict)},
    std::pair<std::string_view, std::string_view>{"ispell_sample.affix", std::string_view(reinterpret_cast<const char*>(ispell_sample_affix), sizeof ispell_sample_affix)},
    std::pair<std::string_view, std::string_view>{"ispell_sample.dict", std::string_view(reinterpret_cast<const char*>(ispell_sample_dict), sizeof ispell_sample_dict)},
    std::pair<std::string_view, std::string_view>{"synonym_sample.syn", std::string_view(reinterpret_cast<const char*>(synonym_sample_syn), sizeof synonym_sample_syn)},
    std::pair<std::string_view, std::string_view>{"thesaurus_sample.ths", std::string_view(reinterpret_cast<const char*>(thesaurus_sample_ths), sizeof thesaurus_sample_ths)},
};

}

namespace {
std::string tsearch_data;
}

void set_tsearch_data_dir(std::string dir) { tsearch_data = std::move(dir); }
const std::string& tsearch_data_dir() noexcept { return tsearch_data; }

std::optional<std::string_view> builtin_tsearch_file(std::string_view name)
{
    for (const auto& [n, data]: files) {
        if (n == name) return data;
    }
    return std::nullopt;
}

}
