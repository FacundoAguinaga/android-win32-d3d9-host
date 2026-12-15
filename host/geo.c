/* kernel32!GetUserGeoID / GetGeoInfoW: the user's country, from the POSIX locale.
 *
 * UE3 reads the GeoID and its friendly name at startup (Arkham Asylum compares
 * the name with "United States" and "Canada" to pick a keyboard/locale path).
 * Android sets LANG/LC_ALL for the app; a country not in the table answers the
 * United States, the most common Windows default, rather than failing. */
#include "host.h"
#include <stdlib.h>
#include <string.h>

enum { GEO_NATION_ = 1, GEO_ISO2_ = 4, GEO_ISO3_ = 5, GEO_RFC1766_ = 6, GEO_LCID_ = 7,
       GEO_FRIENDLYNAME_ = 8, GEO_OFFICIALNAME_ = 9 };

typedef struct {
    const char *country, *friendly, *official, *iso2, *iso3, *rfc1766, *lcid;
    uint32_t geoid;
} geo_entry;

static const geo_entry countries[] = {
    { "US", "United States", "United States", "US", "USA", "en-US", "1033", 244 },
    { "CA", "Canada", "Canada", "CA", "CAN", "en-CA", "4105", 39 },
    { "GB", "United Kingdom", "United Kingdom", "GB", "GBR", "en-GB", "2057", 242 },
    { "AR", "Argentina", "Argentine Republic", "AR", "ARG", "es-AR", "11274", 86 },
    { "ES", "Spain", "Kingdom of Spain", "ES", "ESP", "es-ES", "3082", 217 },
    { "MX", "Mexico", "United Mexican States", "MX", "MEX", "es-MX", "2058", 143 },
    { "BR", "Brazil", "Federative Republic of Brazil", "BR", "BRA", "pt-BR", "1046", 29 },
    { "FR", "France", "French Republic", "FR", "FRA", "fr-FR", "1036", 84 },
    { "DE", "Germany", "Federal Republic of Germany", "DE", "DEU", "de-DE", "1031", 94 },
    { "IT", "Italy", "Italian Republic", "IT", "ITA", "it-IT", "1040", 118 },
    { "JP", "Japan", "Japan", "JP", "JPN", "ja-JP", "1041", 122 },
    { "RU", "Russia", "Russian Federation", "RU", "RUS", "ru-RU", "1049", 203 },
};

static const geo_entry *user_country(void)
{
    const char *locale = getenv("LC_ALL");
    if (!locale || !*locale) locale = getenv("LANG");
    if (!locale || !*locale) return &countries[0];
    /* "es_AR.UTF-8" -> "AR"; a bare language ("de") has no country. */
    const char *underscore = strchr(locale, '_');
    if (!underscore) return &countries[0];
    char country[3] = { underscore[1], underscore[1] ? underscore[2] : 0, 0 };
    for (size_t i = 0; i < sizeof countries / sizeof countries[0]; ++i)
        if (!strcasecmp(country, countries[i].country)) return &countries[i];
    return &countries[0];
}

static const geo_entry *by_geoid(uint32_t geoid)
{
    for (size_t i = 0; i < sizeof countries / sizeof countries[0]; ++i)
        if (countries[i].geoid == geoid) return &countries[i];
    return &countries[0];
}

WINAPI_EXPORT("kernel32.dll", GetUserGeoID, 1)
{
    (void)ARG(0);
    return user_country()->geoid;
}

WINAPI_EXPORT("kernel32.dll", GetGeoInfoW, 5)
{
    uint32_t geoid = ARG(0), type = ARG(1), out = ARG(2), capacity = ARG(3);
    const geo_entry *entry = by_geoid(geoid);
    const char *text = NULL;
    switch (type) {
    case GEO_ISO2_: text = entry->iso2; break;
    case GEO_ISO3_: text = entry->iso3; break;
    case GEO_RFC1766_: text = entry->rfc1766; break;
    case GEO_LCID_: text = entry->lcid; break;
    case GEO_FRIENDLYNAME_: text = entry->friendly; break;
    case GEO_OFFICIALNAME_: text = entry->official; break;
    case GEO_NATION_: text = entry->official; break;
    default: break;
    }
    if (!text) { void_set_last_error(1200u /* ERROR_INVALID_PARAMETER */); return 0; }  /* latitude/longitude omitted */
    uint32_t length = (uint32_t)strlen(text);
    if (!out || !capacity) return length + 1;
    if (capacity < length + 1) { void_set_last_error(122u /* ERROR_INSUFFICIENT_BUFFER */); return 0; }
    void_utf8_to_gw(text, out, capacity);
    return length + 1;
}
