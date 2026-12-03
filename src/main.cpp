#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ESP32Servo.h>
#include <LiquidCrystal_I2C.h>
#include <LittleFS.h>
#include <Preferences.h>
#define ARDUINOJSON_USE_LONG_LONG 1   // horodatages Firebase en ms (> 32 bits)
#include <ArduinoJson.h>
#include <sys/time.h>
#include <time.h>
#include <map>

// ---------- Broches ----------
#define SS_ENTREE    5
#define SS_SORTIE    16
#define RST_PIN      22     // partage par les deux RC522
#define TRIG_ENTREE  25
#define ECHO_ENTREE  34
#define TRIG_SORTIE  26
#define ECHO_SORTIE  35
#define SERVO_ENTREE 13
#define SERVO_SORTIE 14
#define BUZZER       27
#define SDA_LCD      21
#define SCL_LCD      17

// ---------- Reglages ----------
#define ADRESSE_LCD         0x27
#define ANGLE_FERME_ENTREE  80
#define ANGLE_OUVERT_ENTREE 0
#define ANGLE_FERME_SORTIE  110
#define ANGLE_OUVERT_SORTIE 180
#define SEUIL_CM            30
#define IR_OCCUPE           LOW

// ---------- Mode local (sans Internet) ----------
// Sans connexion, l'ESP32 decide seul a partir des copies locales (badges, reservations,
// sejours, tarifs) et enregistre chaque operation dans un fichier d'attente.
// Au retour de la connexion, la file est renvoyee a Firebase dans l'ordre.
#define AUTORISER_SORTIE_IMPAYEE_HORS_LIGNE true  // false : sortie refusee tant que ce n'est pas paye
#define DELAI_BASCULE_LOCAL_MS 600000UL // Firebase prioritaire : mode local seulement apres 10 min d'echecs continus
#define PAUSE_ESSAI_MS        5000UL    // avant ces 10 min : taches de fond reessayees toutes les 5 s
#define PAUSE_HORS_LIGNE_MS   30000UL   // en mode local : nouvel essai de Firebase toutes les 30 s
#define DELAI_HTTP_MS         8000      // une requete ne bloque jamais les barrieres plus de 8 s
#define DELAI_AUTH_MS         15000     // limite reseau de la tache de fond (ne bloque pas les barrieres)
#define ATTENTE_AUTH_MAX_MS   850       // le demarrage n'attend jamais l'authentification plus de 0,85 s
#define MAJ_CACHE_MS          60000UL   // copie locale des badges, sejours et tarifs : toutes les 60 s
#define MAJ_RESA_MS           15000UL
#define OPERATIONS_PAR_SYNCHRO 20       // envoyees par passage dans loop(), pour rester reactif

const char* WIFI_SSID = "Samsung de Michel";
const char* WIFI_PASS = "michel20";
const String DB_URL = "https://kivusmart-park-default-rtdb.europe-west1.firebasedatabase.app";

// Compte Firebase de l'ESP32 (etape D1)
const char* API_KEY      = "AIzaSyCQQEYP0b_KQfCi7pdCG-GTNefZw8C4j5k";
const char* DEVICE_EMAIL = "esp32.parking@kivusmart.park";
const char* DEVICE_PASS  = "Mi20483";

// Badges de secours : reconnus en mode local meme si la copie locale est vide
// (ex. : l'ESP32 n'a encore jamais pu se connecter a Firebase). Format : UID (hexa), type.
struct BadgeSecours { const char* uid; const char* type; };
const BadgeSecours BADGES_SECOURS[] = {
  // {"A1B2C3D4", "personnel"},
};

// ---------- Objets ----------
MFRC522 rfidEntree(SS_ENTREE, RST_PIN);
MFRC522 rfidSortie(SS_SORTIE, RST_PIN);
WiFiClientSecure client;
LiquidCrystal_I2C lcd(ADRESSE_LCD, 16, 2);

// ---------- Portails (entree et sortie) ----------
struct Portail {
  const char* nom;         // "entree" ou "sortie"
  const char* lecteurId;   // "rfid_entree" ou "rfid_sortie"
  int trig, echo;
  int angleFerme, angleOuvert;
  MFRC522* lecteur;
  Servo servo;
  bool vehiculeSignale;
  unsigned long absentDepuis;
  bool ouvert;
  unsigned long ouvertDepuis;
  unsigned long libreDepuis;
  unsigned long pauseJusqua;
};
Portail portailEntree, portailSortie;

// ---------- Places et reservations ----------
const int PINS_IR[4] = {32, 33, 36, 39};   // A-01, A-02, A-03 (SVP), A-04 (SVN)
const char* NOMS_PLACES[4] = {"A-01", "A-02", "A-03", "A-04"};
int etatPlace[4]    = {-1, -1, -1, -1};    // -1 inconnu, 0 libre, 1 occupee
int lectureBrute[4] = {-1, -1, -1, -1};
unsigned long changeDepuis[4] = {0, 0, 0, 0};
bool placesAPublier = false;               // changements a envoyer au retour de la connexion

int nbResa = 0;                            // reservations actives
unsigned long derniereMajResa = 0;
unsigned long derniereMajCache = 0;
unsigned long dernierBattement = 0;

String typeBadge = "";                     // type du dernier badge lu (client, personnel, visiteur)
String deviseTarif = "CDF";                // remplacee par la valeur du noeud tarifs/devise

int nbLibresDispo() {                      // libres physiquement, moins les places reservees
  int libres = 0;
  for (int i = 0; i < 4; i++) if (etatPlace[i] == 0) libres++;
  libres -= nbResa;
  return libres < 0 ? 0 : libres;
}

// ---------- Etat du reseau ----------
bool modeLocal = false;                     // vrai seulement apres 10 min sans reponse de Firebase
unsigned long echecDepuis = 0;             // debut de la serie d'echecs (0 : derniere requete reussie)
unsigned long horsLigneJusqua = 0;         // pas de requete avant cet instant
bool ntpLance = false;
uint32_t numeroDemarrage = 0;              // distingue les redemarrages (horodatage hors ligne)

// ---------- Ecran LCD ----------
bool accueilAffiche = false;
unsigned long messageJusqua = 0;

String pad16(String s) {
  while (s.length() < 16) s += ' ';
  return s.substring(0, 16);
}

void afficher(const String& l1, const String& l2) {
  lcd.setCursor(0, 0); lcd.print(pad16(l1));
  lcd.setCursor(0, 1); lcd.print(pad16(l2));
}

void message(const String& l1, const String& l2, unsigned long dureeMs) {
  afficher(l1, l2);
  messageJusqua = millis() + dureeMs;
  accueilAffiche = false;
}

void afficherAccueil() {
  bool inconnu = false;
  for (int i = 0; i < 4; i++) if (etatPlace[i] == -1) inconnu = true;
  String l2;
  if (inconnu) l2 = "Libres:- Resa:" + String(nbResa);
  else         l2 = "Libres:" + String(nbLibresDispo()) + " Resa:" + String(nbResa);
  afficher(modeLocal ? "KivuSmart local" : "KivuSmart Park", l2);
  accueilAffiche = true;
}

String formatDuree(unsigned long sec) {
  if (sec < 120) return String(sec) + " s";
  if (sec < 7200) return String(sec / 60) + " min";
  unsigned long m = (sec % 3600) / 60;
  return String(sec / 3600) + "h" + (m < 10 ? "0" : "") + String(m);
}

String formatMontant(double m) {
  if (deviseTarif == "CDF") return String((long)(m + 0.5));   // francs : pas de decimales
  return String(m, 2);
}

String u64(unsigned long long v) {
  char tampon[24];
  snprintf(tampon, sizeof(tampon), "%llu", v);
  return String(tampon);
}

// Heure reelle en ms (0 tant que l'heure n'a jamais ete recue par Internet depuis le demarrage).
// Une fois recue, l'horloge interne continue de tourner meme sans connexion.
unsigned long long epochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec < 1700000000) return 0;
  return (unsigned long long)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

void marquerEnLigne() {
  echecDepuis = 0;
  horsLigneJusqua = millis();
  if (modeLocal) {
    modeLocal = false;
    accueilAffiche = false;
    Serial.println(">>> Firebase repond : retour en ligne");
  }
}

// Echec de Firebase. Le mode local n'est active qu'apres 10 min d'echecs continus ;
// avant, chaque badge interroge d'abord Firebase.
void passerHorsLigne(const char* raison) {
  if (echecDepuis == 0) {
    echecDepuis = millis() | 1;
    Serial.println(String(">>> Firebase injoignable (") + raison + ") : nouvel essai, mode local dans 10 min si ca dure");
  }
  if (!modeLocal && millis() - echecDepuis >= DELAI_BASCULE_LOCAL_MS) {
    modeLocal = true;
    accueilAffiche = false;
    Serial.println(String(">>> 10 min sans Firebase : mode local (") + raison + ")");
  }
  horsLigneJusqua = millis() + (modeLocal ? PAUSE_HORS_LIGNE_MS : PAUSE_ESSAI_MS);
}

bool wifiOk() { return WiFi.status() == WL_CONNECTED; }
bool enPause() { return (long)(millis() - horsLigneJusqua) < 0; }
bool reseauDispo() { return wifiOk() && !enPause(); }

// ---------- Authentification Firebase (compte de l'ESP32) ----------
// L'authentification tourne dans une tache de fond (coeur 0) avec son propre client TLS :
// elle ne bloque jamais les barrieres ni le demarrage. Connexion par mot de passe une seule
// fois ; ensuite le jeton est seulement renouvele avec le « refreshToken », garde en memoire
// (Preferences) meme apres un redemarrage.
SemaphoreHandle_t verrouJeton;
String jetonPartage = "";
volatile bool jetonValide = false;
volatile bool demandeRenouvellement = false;
String refreshToken = "";

// Valeur texte d'une cle dans un JSON mis en forme par Google : "cle": "valeur"
String extraireJson(const String& json, const String& cle) {
  int d = json.indexOf("\"" + cle + "\"");
  if (d < 0) return "";
  d = json.indexOf(':', d);
  if (d < 0) return "";
  int q1 = json.indexOf('"', d);
  if (q1 < 0) return "";
  int q2 = json.indexOf('"', q1 + 1);
  return (q2 < 0) ? "" : json.substring(q1 + 1, q2);
}

bool jetonDispo() { return jetonValide; }

String lireJeton() {
  xSemaphoreTake(verrouJeton, portMAX_DELAY);
  String j = jetonPartage;
  xSemaphoreGive(verrouJeton);
  return j;
}

void poserJeton(const String& j) {
  xSemaphoreTake(verrouJeton, portMAX_DELAY);
  jetonPartage = j;
  xSemaphoreGive(verrouJeton);
  jetonValide = (j != "");
}

// Jeton refuse par Firebase : la tache de fond en demande un nouveau
void invaliderJeton() {
  jetonValide = false;
  demandeRenouvellement = true;
}

void sauverRefreshToken(const String& r) {
  if (r == refreshToken) return;
  refreshToken = r;
  Preferences p;
  p.begin("kivu", false);
  p.putString("refresh", r);
  p.end();
}

// Un essai : renouvellement si un refreshToken existe, sinon connexion par mot de passe.
// Renvoie la duree de validite du jeton en secondes (0 en cas d'echec).
unsigned long essaiAuthentification(WiFiClientSecure& tls) {
  bool parRefresh = (refreshToken != "");
  HTTPClient http;
  http.setConnectTimeout(DELAI_AUTH_MS);
  http.setTimeout(DELAI_AUTH_MS);
  unsigned long t0 = millis();
  int code;
  if (parRefresh) {
    http.begin(tls, String("https://securetoken.googleapis.com/v1/token?key=") + API_KEY);
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    code = http.POST("grant_type=refresh_token&refresh_token=" + refreshToken);
  } else {
    http.begin(tls, String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + API_KEY);
    http.addHeader("Content-Type", "application/json");
    code = http.POST(String("{\"email\":\"") + DEVICE_EMAIL + "\",\"password\":\"" + DEVICE_PASS +
                     "\",\"returnSecureToken\":true}");
  }
  String rep = (code > 0) ? http.getString() : "";
  http.end();
  String mode = parRefresh ? "renouvellement" : "connexion";

  if (code <= 0 || code >= 500) {
    char err[100] = "";
    tls.lastError(err, sizeof(err));
    Serial.println("Authentification (" + mode + ") : injoignable apres " + String(millis() - t0) +
                   " ms (code " + String(code) + " " + HTTPClient::errorToString(code) + ", TLS : " + err +
                   ", memoire libre " + String(ESP.getFreeHeap()) + ")");
    return 0;
  }
  if (code != 200) {
    Serial.println("Authentification (" + mode + ") : REFUS " + String(code) + " " + extraireJson(rep, "message"));
    if (parRefresh) sauverRefreshToken("");   // refreshToken perime : prochain essai par mot de passe
    return 0;
  }
  String j = extraireJson(rep, parRefresh ? "id_token" : "idToken");
  String r = extraireJson(rep, parRefresh ? "refresh_token" : "refreshToken");
  unsigned long duree = strtoul(extraireJson(rep, parRefresh ? "expires_in" : "expiresIn").c_str(), nullptr, 10);
  if (j == "") { Serial.println("Authentification : reponse sans jeton"); return 0; }
  if (r != "") sauverRefreshToken(r);
  poserJeton(j);
  Serial.println("Authentification Firebase OK (" + mode + ", " + String(millis() - t0) + " ms)");
  return duree ? duree : 3600;
}

void tacheAuthentification(void*) {
  WiFiClientSecure tls;
  tls.setInsecure();
  tls.setHandshakeTimeout(DELAI_AUTH_MS / 1000);
  unsigned long prochainEssai = 0;   // millis()
  unsigned long attente = 2000;      // apres un echec : 2 s, 4 s, 8 s... jusqu'a 30 s
  for (;;) {
    bool aFaire = demandeRenouvellement || (long)(millis() - prochainEssai) >= 0;
    if (aFaire && WiFi.status() == WL_CONNECTED) {
      demandeRenouvellement = false;
      unsigned long duree = essaiAuthentification(tls);
      if (duree) {
        attente = 2000;
        // renouvellement 5 min avant l'expiration ; l'ancien jeton reste utilisable d'ici la
        prochainEssai = millis() + (duree > 600 ? duree - 300 : duree / 2) * 1000UL;
      } else {
        prochainEssai = millis() + attente;
        attente = min(attente * 2, 30000UL);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void demarrerAuthentification() {
  verrouJeton = xSemaphoreCreateMutex();
  Preferences p;
  p.begin("kivu", true);
  refreshToken = p.getString("refresh", "");
  p.end();
  xTaskCreatePinnedToCore(tacheAuthentification, "auth", 10240, nullptr, 1, nullptr, 0);
}

// ---------- Firebase : requete de base ----------
// Renvoie le code HTTP (-1 si le reseau ou le serveur est injoignable).
// Firebase repond 401 dans deux cas : jeton expire (renouvele en tache de fond) ou refus des regles
// de securite (« Permission denied », regle .write ou .validate) : on renvoie alors 403.
#define REFUS_REGLES 403
int requete(const char* methode, const String& path, const String& corps, String* reponse) {
  if (reponse) *reponse = "";
  if (!wifiOk()) { passerHorsLigne("Wi-Fi absent"); return -1; }
  if (!jetonDispo()) {                       // authentification en cours (tache de fond) : mode local
    passerHorsLigne("authentification en cours");
    return -1;
  }
  HTTPClient http;
  http.setConnectTimeout(DELAI_HTTP_MS);
  http.setTimeout(DELAI_HTTP_MS);
  if (!http.begin(client, DB_URL + path + ".json?auth=" + lireJeton())) {
    passerHorsLigne("connexion impossible");
    return -1;
  }
  int code;
  if (strcmp(methode, "GET") == 0) {
    code = http.GET();
  } else {
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(methode, corps);
  }
  String corpsRep = (code == 200 || code == 401) ? http.getString() : String("");
  if (reponse && code == 200) *reponse = corpsRep;
  http.end();
  if (code == 401 && corpsRep.indexOf("ermission denied") >= 0) { marquerEnLigne(); return REFUS_REGLES; }
  if (code == 401) {                          // jeton refuse : renouvele en tache de fond
    Serial.println("Jeton refuse par Firebase : renouvellement demande");
    invaliderJeton();
    return 401;
  }
  if (code <= 0 || code >= 500) {
    Serial.println(String("Requete ") + methode + " " + path + " : echec " + String(code) + " " +
                   (code <= 0 ? HTTPClient::errorToString(code) : String("")));
    passerHorsLigne("serveur injoignable");
    return -1;
  }
  marquerEnLigne();
  return code;
}

String dbGet(const String& path) {
  String rep;
  return (requete("GET", path, "", &rep) == 200) ? rep : String("ERREUR");
}

// ---------- File d'attente (operations enregistrees hors ligne) ----------
const char* FICHIER_ATTENTE = "/attente.txt";
int nbAttente = 0;
int totalSynchro = 0;

// Une ligne par operation : demarrage, millis, heure (ms), methode, chemin, corps JSON.
// Les horodatages serveur sont remplaces par __TS__, recalcule a l'envoi.
void mettreEnAttente(const char* methode, const String& path, String corps) {
  corps.replace("{\".sv\":\"timestamp\"}", "__TS__");
  File f = LittleFS.open(FICHIER_ATTENTE, FILE_APPEND);
  if (!f) { Serial.println("Stockage local indisponible : operation perdue " + path); return; }
  f.print(String(numeroDemarrage) + '\t' + String(millis()) + '\t' + u64(epochMs()) + '\t' +
          methode + '\t' + path + '\t' + corps + '\n');
  f.close();
  nbAttente++;
  Serial.println("[local] en attente (" + String(nbAttente) + ") : " + methode + " " + path);
}

// ---------- Operations refusees par Firebase ----------
// Une operation refusee (regles de securite, validation, donnees invalides) ne passera jamais :
// on ne la renvoie pas, mais elle n'est plus perdue en silence. Elle est
//  1. gardee dans /rejets.txt (memoire de l'ESP32, pour la retrouver plus tard),
//  2. signalee dans Firebase sous /alertes (notification a l'administrateur),
//  3. comptee dans equipements/esp32_01/rejets.
const char* FICHIER_REJETS = "/rejets.txt";
const size_t TAILLE_MAX_REJETS = 64 * 1024;
int nbRejets = 0;

String echapperJson(String s) {
  s.replace("\\", "\\\\");
  s.replace("\"", "\\\"");
  s.replace("\t", " ");
  s.replace("\n", " ");
  return s;
}

void signalerRejet(const String& methode, const String& path, const String& corps, int code) {
  nbRejets++;
  Serial.println("!!! Operation refusee par Firebase (code " + String(code) + ") : " + methode + " " + path);

  File f = LittleFS.open(FICHIER_REJETS, FILE_APPEND);
  if (f) {
    if (f.size() < TAILLE_MAX_REJETS)
      f.print(u64(epochMs()) + '\t' + String(code) + '\t' + methode + '\t' + path + '\t' + corps + '\n');
    f.close();
  }

  String extrait = corps.length() > 300 ? corps.substring(0, 300) + "..." : corps;
  requete("POST", "/alertes",
          "{\"type\":\"synchro_rejet\",\"equipement\":\"esp32_01\",\"methode\":\"" + methode +
          "\",\"chemin\":\"" + echapperJson(path) + "\",\"code\":" + String(code) +
          ",\"donnees\":\"" + echapperJson(extrait) + "\",\"ts\":{\".sv\":\"timestamp\"}}", nullptr);
}

// Etat de l'ESP32 : en ligne, operations en attente de synchronisation, operations refusees
void publierEtat() {
  requete("PATCH", "/equipements/esp32_01",
          "{\"enLigne\":true,\"enAttente\":" + String(nbAttente) + ",\"rejets\":" + String(nbRejets) +
          ",\"dernierSignal\":{\".sv\":\"timestamp\"}}", nullptr);
}

// Ecrit dans Firebase, ou garde l'operation pour plus tard si la connexion manque.
bool ecrire(const char* methode, const String& path, const String& corps) {
  if (nbAttente == 0 && reseauDispo()) {   // file vide : sinon on respecte l'ordre des operations
    int code = requete(methode, path, corps, nullptr);
    if (code == 200) return true;
    if (code > 0 && code != 401) {           // refus definitif : inutile de reessayer
      signalerRejet(methode, path, corps, code);
      return false;
    }
  }
  mettreEnAttente(methode, path, corps);     // reseau ou jeton indisponible : on reessaiera
  return false;
}

String champ(const String& ligne, int n) {      // n-ieme champ separe par des tabulations
  int debut = 0;
  for (int i = 0; i < n; i++) {
    debut = ligne.indexOf('\t', debut);
    if (debut < 0) return "";
    debut++;
  }
  int fin = ligne.indexOf('\t', debut);
  return (fin < 0) ? ligne.substring(debut) : ligne.substring(debut, fin);
}

String resteApres(const String& ligne, int n) {  // tout ce qui suit le n-ieme separateur
  int debut = 0;
  for (int i = 0; i < n; i++) {
    debut = ligne.indexOf('\t', debut);
    if (debut < 0) return "";
    debut++;
  }
  return ligne.substring(debut);
}

// UID comparable : majuscules, sans espaces ni separateurs ("a1:b2 c3-d4" -> "A1B2C3D4")
String normUid(const String& s) {
  String r;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (isxdigit((unsigned char)c)) r += (char)toupper((unsigned char)c);
  }
  return r;
}

int compterLignes(const char* nom) {
  File f = LittleFS.open(nom, FILE_READ);
  if (!f) return 0;
  int n = 0;
  while (f.available()) if (f.read() == '\n') n++;
  f.close();
  return n;
}

void rafraichirCaches();
void publierPlaces();

void synchroniser() {
  if (nbAttente == 0 || !reseauDispo()) return;
  if (totalSynchro == 0) publierEtat();      // debut : l'application voit combien d'operations arrivent

  File f = LittleFS.open(FICHIER_ATTENTE, FILE_READ);
  if (!f) { nbAttente = 0; return; }

  int envoyes = 0;
  bool coupure = false;
  size_t reprise = 0;
  unsigned long long maintenant = epochMs();
  while (f.available() && envoyes < OPERATIONS_PAR_SYNCHRO) {
    reprise = f.position();
    String ligne = f.readStringUntil('\n');
    ligne.trim();
    if (ligne.length() == 0) continue;

    uint32_t boot = strtoul(champ(ligne, 0).c_str(), nullptr, 10);
    unsigned long ms = strtoul(champ(ligne, 1).c_str(), nullptr, 10);
    unsigned long long ep = strtoull(champ(ligne, 2).c_str(), nullptr, 10);
    String methode = champ(ligne, 3);
    String path = champ(ligne, 4);
    String corps = resteApres(ligne, 5);

    // Horodatage : heure reelle connue au moment de l'operation, sinon recalculee
    // depuis millis() (meme demarrage), sinon heure du serveur a la synchronisation.
    String ts;
    if (ep != 0) ts = u64(ep);
    else if (boot == numeroDemarrage && maintenant != 0) ts = u64(maintenant - (unsigned long long)(millis() - ms));
    else ts = "{\".sv\":\"timestamp\"}";
    corps.replace("__TS__", ts);

    int code = requete(methode.c_str(), path, corps, nullptr);
    if (code <= 0 || code == 401) { coupure = true; break; }   // reseau ou jeton : on reessaiera plus tard
    if (code != 200) signalerRejet(methode, path, corps, code); // refus definitif : signale, puis retire
    envoyes++;
    reprise = f.position();
  }

  if (!coupure && !f.available()) {
    f.close();
    LittleFS.remove(FICHIER_ATTENTE);
    nbAttente = 0;
  } else {
    // on garde uniquement les operations non envoyees
    File g = LittleFS.open("/attente.tmp", FILE_WRITE);
    f.seek(reprise);
    uint8_t tampon[256];
    size_t n;
    while ((n = f.read(tampon, sizeof(tampon))) > 0) g.write(tampon, n);
    f.close();
    g.close();
    LittleFS.remove(FICHIER_ATTENTE);
    LittleFS.rename("/attente.tmp", FICHIER_ATTENTE);
    nbAttente = compterLignes(FICHIER_ATTENTE);
  }

  totalSynchro += envoyes;
  if (envoyes > 0) Serial.println("Synchro : " + String(envoyes) + " envoyee(s), " + String(nbAttente) + " restante(s)");
  if (nbAttente > 0 && envoyes > 0 && !coupure) publierEtat();   // progression

  if (nbAttente == 0 && totalSynchro > 0) {
    // signale la fin de la synchronisation (notification dans l'application)
    requete("PATCH", "/equipements/esp32_01",
            "{\"enLigne\":true,\"enAttente\":0,\"rejets\":" + String(nbRejets) + ",\"dernierSignal\":{\".sv\":\"timestamp\"},"
            "\"synchro\":{\"ts\":{\".sv\":\"timestamp\"},\"nb\":" + String(totalSynchro) + "}}", nullptr);
    Serial.println("Synchronisation terminee : " + String(totalSynchro) + " operation(s)");
    totalSynchro = 0;
    publierPlaces();
    derniereMajCache = 0;                      // copies locales relues au prochain tour
  }
}

// ---------- Copies locales (badges, reservations, sejours, tarifs) ----------
struct BadgeLocal { char statut; String type; };           // statut : A actif, S suspendu, ? autre
struct SejourLocal {
  unsigned long long entreeMs;   // heure reelle d'entree (0 si inconnue)
  uint32_t boot;                 // demarrage pendant lequel millis() est valable (0 : aucun)
  unsigned long entreeMillis;
  String placeId;
  bool paye;
  double montantPaye;
};
std::map<String, BadgeLocal> badgesLocaux;
std::map<String, String> resasLocales;                       // badge -> place reservee
std::map<String, SejourLocal> sejoursLocaux;                 // badges presents dans le parking
String tarifsLocaux = "";

String memoBadges, memoResa, memoSejours, memoTarifs;        // evite de reecrire la flash pour rien

void ecrireFichier(const char* nom, const String& contenu, String& memo) {
  if (contenu == memo) return;
  File f = LittleFS.open(nom, FILE_WRITE);
  if (!f) return;
  f.print(contenu);
  f.close();
  memo = contenu;
}

String lireFichier(const char* nom) {
  File f = LittleFS.open(nom, FILE_READ);
  if (!f) return "";
  String s = f.readString();
  f.close();
  return s;
}

void sauverBadges() {
  String s;
  for (auto& b : badgesLocaux) s += b.first + '\t' + b.second.statut + '\t' + b.second.type + '\n';
  ecrireFichier("/badges.txt", s, memoBadges);
}

void sauverResas() {
  String s;
  for (auto& r : resasLocales) s += r.first + '\t' + r.second + '\n';
  ecrireFichier("/resa.txt", s, memoResa);
}

void sauverSejours() {
  String s;
  for (auto& e : sejoursLocaux) {
    s += e.first + '\t' + u64(e.second.entreeMs) + '\t' + String(e.second.boot) + '\t' +
         String(e.second.entreeMillis) + '\t' + e.second.placeId + '\t' + (e.second.paye ? "1" : "0") +
         '\t' + String(e.second.montantPaye, 2) + '\n';
  }
  ecrireFichier("/sejours.txt", s, memoSejours);
}

// Parcourt un fichier ligne par ligne
template <typename F> void pourChaqueLigne(const String& contenu, F action) {
  int debut = 0;
  while (debut < (int)contenu.length()) {
    int fin = contenu.indexOf('\n', debut);
    if (fin < 0) fin = contenu.length();
    String l = contenu.substring(debut, fin);
    if (l.length() > 0) action(l);
    debut = fin + 1;
  }
}

void chargerCaches() {
  memoBadges = lireFichier("/badges.txt");
  pourChaqueLigne(memoBadges, [](const String& l) {
    String st = champ(l, 1);
    badgesLocaux[normUid(champ(l, 0))] = {st.length() ? st[0] : '?', champ(l, 2)};
  });
  String liste;
  for (auto& b : badgesLocaux) liste += " " + b.first + "(" + b.second.statut + ")";
  Serial.println("Badges en copie locale :" + (liste.length() ? liste : String(" aucun")));
  memoResa = lireFichier("/resa.txt");
  pourChaqueLigne(memoResa, [](const String& l) { resasLocales[champ(l, 0)] = champ(l, 1); });
  memoSejours = lireFichier("/sejours.txt");
  pourChaqueLigne(memoSejours, [](const String& l) {
    SejourLocal s;
    s.entreeMs = strtoull(champ(l, 1).c_str(), nullptr, 10);
    s.boot = 0;                                  // millis() d'un demarrage precedent : inutilisable
    s.entreeMillis = 0;
    s.placeId = champ(l, 4);
    s.paye = champ(l, 5) == "1";
    s.montantPaye = champ(l, 6).toFloat();
    sejoursLocaux[champ(l, 0)] = s;
  });
  tarifsLocaux = memoTarifs = lireFichier("/tarifs.json");
  nbResa = resasLocales.size();
  Serial.println("Copies locales : " + String(badgesLocaux.size()) + " badge(s), " +
                 String(resasLocales.size()) + " reservation(s), " + String(sejoursLocaux.size()) +
                 " sejour(s) en cours, tarifs " + (tarifsLocaux.length() ? "OK" : "absents"));
}

double nombre(JsonVariantConst v) {             // accepte 1500 comme "1500"
  if (v.is<const char*>()) return atof(v.as<const char*>());
  return v.as<double>();
}

bool rafraichirResa() {
  String rep;
  if (requete("GET", "/reservations", "", &rep) != 200) return false;
  JsonDocument filtre;
  filtre["*"]["statut"] = true;
  filtre["*"]["placeId"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, rep, DeserializationOption::Filter(filtre))) return false;
  std::map<String, String> nouv;
  for (JsonPairConst kv : doc.as<JsonObjectConst>()) {
    if (strcmp(kv.value()["statut"] | "", "active") == 0)
      nouv[kv.key().c_str()] = String(kv.value()["placeId"] | "");
  }
  resasLocales.swap(nouv);
  sauverResas();
  if ((int)resasLocales.size() != nbResa) { nbResa = resasLocales.size(); accueilAffiche = false; }
  return true;
}

// Relit badges, reservations, sejours et tarifs (seulement quand la file est vide :
// sinon Firebase n'a pas encore recu les operations faites hors ligne).
// Lectures globales refusees par les regles (role « device » : lecture badge par badge seulement).
// On ne les retente pas a chaque tour ; la copie se remplit alors a chaque badge lu en ligne.
bool lectureBadgesRefusee = false, lectureSejoursRefusee = false;

void rafraichirCaches() {
  if (nbAttente > 0) return;
  String rep;
  int code = lectureBadgesRefusee ? REFUS_REGLES : requete("GET", "/badges", "", &rep);
  if (code == REFUS_REGLES && !lectureBadgesRefusee) {
    lectureBadgesRefusee = true;
    Serial.println("Lecture de /badges refusee par les regles : copie locale remplie badge par badge");
  }
  if (code <= 0) return;                       // reseau perdu : on reessaiera

  if (code == 200) {
    JsonDocument filtre;
    filtre["*"]["statut"] = true;
    filtre["*"]["type"] = true;
    JsonDocument doc;
    if (!deserializeJson(doc, rep, DeserializationOption::Filter(filtre))) {
      std::map<String, BadgeLocal> nouv;
      for (JsonPairConst kv : doc.as<JsonObjectConst>()) {
        const char* st = kv.value()["statut"] | "";
        char c = strcmp(st, "actif") == 0 ? 'A' : (strcmp(st, "suspendu") == 0 ? 'S' : '?');
        nouv[normUid(kv.key().c_str())] = {c, String(kv.value()["type"] | "")};
      }
      badgesLocaux.swap(nouv);
      sauverBadges();
      Serial.println("Copie locale des badges : " + String(badgesLocaux.size()) + " badge(s)");
    }
  }

  rafraichirResa();

  code = lectureSejoursRefusee ? REFUS_REGLES : requete("GET", "/sejours", "", &rep);
  if (code == REFUS_REGLES && !lectureSejoursRefusee) {
    lectureSejoursRefusee = true;
    Serial.println("Lecture de /sejours refusee par les regles : copie locale des sejours faits ici seulement");
  }
  if (code == 200) {
    JsonDocument filtre;
    for (const char* c : {"statut", "entreeTs", "paiement", "montant", "placeId"}) filtre["*"][c] = true;
    JsonDocument doc;
    if (!deserializeJson(doc, rep, DeserializationOption::Filter(filtre))) {
      std::map<String, SejourLocal> nouv;
      for (JsonPairConst kv : doc.as<JsonObjectConst>()) {
        JsonVariantConst v = kv.value();
        if (strcmp(v["statut"] | "", "en_cours") != 0) continue;
        String uid = kv.key().c_str();
        SejourLocal s;
        s.entreeMs = v["entreeTs"].as<unsigned long long>();
        s.boot = 0;
        s.entreeMillis = 0;
        auto ancien = sejoursLocaux.find(uid);   // garde le repere millis() d'une entree faite ici
        if (ancien != sejoursLocaux.end() && ancien->second.boot == numeroDemarrage) {
          s.boot = ancien->second.boot;
          s.entreeMillis = ancien->second.entreeMillis;
        }
        s.placeId = String(v["placeId"] | "");
        s.paye = strcmp(v["paiement"] | "", "paye") == 0;
        s.montantPaye = s.paye ? nombre(v["montant"]) : 0;
        nouv[uid] = s;
      }
      sejoursLocaux.swap(nouv);
      sauverSejours();
    }
  }

  if (requete("GET", "/tarifs", "", &rep) == 200 && rep != "null") {
    tarifsLocaux = rep;
    ecrireFichier("/tarifs.json", rep, memoTarifs);
  }
}

// ---------- Badges ----------
String statutBadge(const String& uid) {
  typeBadge = "";
  String rep = dbGet("/badges/" + uid);
  if (rep == "ERREUR") return "erreur";
  Serial.println("Firebase /badges/" + uid + " -> " + rep);
  typeBadge = extraireJson(rep, "type");
  String statut = "inconnu";
  if (rep.indexOf("\"actif\"") >= 0) statut = "actif";
  else if (rep.indexOf("\"suspendu\"") >= 0) statut = "suspendu";
  // la copie locale suit la base
  if (statut == "inconnu") badgesLocaux.erase(uid);
  else badgesLocaux[uid] = {statut == "actif" ? 'A' : 'S', typeBadge};
  sauverBadges();
  return statut;
}

String statutBadgeLocal(const String& uid) {
  typeBadge = "";
  auto b = badgesLocaux.find(normUid(uid));
  if (b == badgesLocaux.end()) {
    for (const BadgeSecours& s : BADGES_SECOURS) {
      if (normUid(s.uid) == normUid(uid)) { typeBadge = s.type; return "actif"; }
    }
    Serial.println("[local] " + uid + " absent de la copie locale (" + String(badgesLocaux.size()) +
                   " badge(s) connus) : un badge n'y entre qu'apres une lecture en ligne reussie");
    return "inconnu";
  }
  typeBadge = b->second.type;
  if (b->second.statut == 'A') return "actif";
  if (b->second.statut == 'S') return "suspendu";
  return "inconnu";
}

// ---------- Sejours, tarif et paiement ----------
void demarrerSejour(const String& uid, const String& place, bool horsLigne) {
  String corps = "{\"statut\":\"en_cours\",\"entreeTs\":{\".sv\":\"timestamp\"}";
  if (place != "") corps += ",\"placeId\":\"" + place + "\"";
  if (horsLigne) corps += ",\"horsLigne\":true";
  corps += "}";
  ecrire("PUT", "/sejours/" + uid, corps);          // PUT : efface les champs du sejour precedent

  SejourLocal s;
  s.entreeMs = epochMs();
  s.boot = numeroDemarrage;
  s.entreeMillis = millis();
  s.placeId = place;
  s.paye = false;
  s.montantPaye = 0;
  sejoursLocaux[uid] = s;
  sauverSejours();
}

// Montant a payer pour une duree donnee, selon le tarif du type de badge (copie locale des tarifs)
double montantLocal(const String& type, long dureeSec) {
  if (tarifsLocaux == "") {
    Serial.println("Tarifs inconnus : sortie sans paiement");
    return 0;
  }
  JsonDocument t;
  if (deserializeJson(t, tarifsLocaux)) return 0;
  const char* d = t["devise"];
  if (d && *d) deviseTarif = d;

  JsonVariantConst x = t[(type != "") ? type.c_str() : "visiteur"];
  if (x.isNull()) x = t["visiteur"];                 // type inconnu : tarif visiteur
  if (x.isNull()) return 0;

  double prix = nombre(x["prixTranche"]);
  long trancheMin = (long)nombre(x["trancheMin"]);
  long gratuitMin = (long)nombre(x["minutesGratuites"]);
  if (trancheMin <= 0) trancheMin = 60;

  long payantSec = dureeSec - gratuitMin * 60;
  if (payantSec <= 0 || prix <= 0) return 0;
  long tranches = (payantSec + trancheMin * 60 - 1) / (trancheMin * 60);   // tranche entamee = due
  return tranches * prix;
}

double calculerMontant(const String& type, long dureeSec) {
  String rep;
  if (requete("GET", "/tarifs", "", &rep) == 200 && rep != "null") {   // tarifs a jour si possible
    tarifsLocaux = rep;
    ecrireFichier("/tarifs.json", rep, memoTarifs);
  }
  return montantLocal(type, dureeSec);
}

// ---------- Firebase : lecture des reponses JSON simples ----------
String extraire(const String& json, const String& cle) {              // "cle":"valeur"
  String motif = "\"" + cle + "\":\"";
  int debut = json.indexOf(motif);
  if (debut < 0) return "";
  debut += motif.length();
  int fin = json.indexOf('"', debut);
  return (fin < 0) ? "" : json.substring(debut, fin);
}

unsigned long long extraireNombre(const String& json, const String& cle) {   // "cle":123456
  String motif = "\"" + cle + "\":";
  int debut = json.indexOf(motif);
  if (debut < 0) return 0;
  return strtoull(json.c_str() + debut + motif.length(), nullptr, 10);
}

double extraireDecimal(const String& json, const String& cle) {       // "cle":1.5
  String motif = "\"" + cle + "\":";
  int debut = json.indexOf(motif);
  if (debut < 0) return 0;
  return strtod(json.c_str() + debut + motif.length(), nullptr);
}

struct ResultatSortie {
  bool autorise;
  long dureeSec;      // -1 si inconnue
  double montant;
  String paiement;    // gratuit, paye, impaye, sans_sejour, erreur (en ligne) ; differe, a_verifier (local)
};

ResultatSortie evaluerSortie(const String& uid, const String& type) {
  ResultatSortie r;
  r.autorise = true; r.dureeSec = -1; r.montant = 0; r.paiement = "sans_sejour";

  String sej = dbGet("/sejours/" + uid);
  if (sej == "ERREUR") { r.autorise = false; r.paiement = "erreur"; return r; }
  if (sej.indexOf("\"statut\":\"en_cours\"") < 0) return r;      // aucun sejour en cours

  // heure de verification fixee par le serveur, puis relue pour calculer la duree
  if (requete("PATCH", "/sejours/" + uid, "{\"verifTs\":{\".sv\":\"timestamp\"}}", nullptr) != 200) {
    r.autorise = false; r.paiement = "erreur"; return r;
  }
  String apres = dbGet("/sejours/" + uid);
  unsigned long long entree = extraireNombre(apres, "entreeTs");
  unsigned long long maintenant = extraireNombre(apres, "verifTs");
  if (apres == "ERREUR" || entree == 0 || maintenant < entree) { r.autorise = false; r.paiement = "erreur"; return r; }
  r.dureeSec = (long)((maintenant - entree) / 1000);

  if (extraire(sej, "paiement") == "paye") {
    r.paiement = "paye";
    r.montant = extraireDecimal(sej, "montant");               // le montant paye ne change plus
  } else {
    r.montant = calculerMontant(type, r.dureeSec);
    if (r.montant <= 0) { r.paiement = "gratuit"; r.montant = 0; }
    else                { r.paiement = "impaye"; r.autorise = false; }
  }

  String corps = "{\"dureeSec\":" + String(r.dureeSec) +
                 ",\"dureeMin\":" + String((r.dureeSec + 59) / 60) +
                 ",\"montant\":" + String(r.montant, 2) +
                 ",\"paiement\":\"" + r.paiement + "\"";
  if (r.autorise) corps += ",\"statut\":\"termine\",\"sortieTs\":" + u64(maintenant);
  corps += "}";
  ecrire("PATCH", "/sejours/" + uid, corps);
  return r;
}

// Meme calcul sans Internet, a partir de la copie locale du sejour.
long dureeLocale(const SejourLocal& s) {
  if (s.boot == numeroDemarrage && s.boot != 0) return (long)((millis() - s.entreeMillis) / 1000);
  unsigned long long n = epochMs();
  if (n != 0 && s.entreeMs != 0 && n > s.entreeMs) return (long)((n - s.entreeMs) / 1000);
  return -1;
}

ResultatSortie evaluerSortieLocale(const String& uid, const String& type) {
  ResultatSortie r;
  r.autorise = true; r.dureeSec = -1; r.montant = 0; r.paiement = "sans_sejour";

  auto s = sejoursLocaux.find(uid);
  if (s == sejoursLocaux.end()) return r;          // aucune entree connue

  r.dureeSec = dureeLocale(s->second);
  if (s->second.paye) {
    r.paiement = "paye";
    r.montant = s->second.montantPaye;
  } else if (r.dureeSec < 0) {
    r.paiement = "a_verifier";                     // heure d'entree inconnue apres un redemarrage
  } else {
    r.montant = montantLocal(type, r.dureeSec);
    if (r.montant <= 0) { r.paiement = "gratuit"; r.montant = 0; }
    else {
      // le paiement a peut-etre ete fait dans l'application pendant la coupure : on ne peut
      // pas le verifier, la dette est donc enregistree et reglee a la reception.
      r.paiement = AUTORISER_SORTIE_IMPAYEE_HORS_LIGNE ? "differe" : "impaye";
      r.autorise = AUTORISER_SORTIE_IMPAYEE_HORS_LIGNE;
    }
  }

  if (r.autorise) {
    // fin du sejour, sans toucher au champ « paiement » (il a pu changer dans l'application)
    String corps = "{\"statut\":\"termine\",\"sortieTs\":{\".sv\":\"timestamp\"},\"horsLigne\":true,"
                   "\"paiementSortie\":\"" + r.paiement + "\"";
    if (r.dureeSec >= 0) corps += ",\"dureeSec\":" + String(r.dureeSec) + ",\"dureeMin\":" + String((r.dureeSec + 59) / 60);
    if (r.paiement != "paye") corps += ",\"montantSortie\":" + String(r.montant, 2);
    corps += "}";
    ecrire("PATCH", "/sejours/" + uid, corps);
  }
  return r;
}

// ---------- Journal et places ----------
void logAcces(const String& uid, const String& type, const String& motif,
              const String& lecteur, const String& extra = "") {
  ecrire("POST", "/acces", "{\"badgeId\":\"" + uid + "\",\"type\":\"" + type +
         "\",\"motif\":\"" + motif + "\",\"lecteur\":\"" + lecteur + "\"" + extra +
         ",\"equipement\":\"esp32_01\",\"ts\":{\".sv\":\"timestamp\"}}");
}

bool ecrirePlace(int i, bool occupee) {
  String corps = "{\"zone\":\"A\",\"capteur\":\"IR-0" + String(i + 1) +
                 "\",\"equipement\":\"esp32_01\",\"etat\":\"";
  corps += occupee ? "occupee" : "libre";
  corps += "\",\"maj\":{\".sv\":\"timestamp\"}";
  corps += occupee ? ",\"depuis\":{\".sv\":\"timestamp\"}"
                   : ",\"depuis\":null,\"badgeId\":null";
  corps += "}";
  return requete("PATCH", "/places/" + String(NOMS_PLACES[i]), corps, nullptr) == 200;
}

// Etat actuel des places, envoye au retour de la connexion (pas besoin de tout l'historique)
void publierPlaces() {
  for (int i = 0; i < 4; i++) {
    if (etatPlace[i] == -1) continue;
    if (!ecrirePlace(i, etatPlace[i] == 1)) { placesAPublier = true; return; }
  }
  placesAPublier = false;
}

void majPlaces() {
  for (int i = 0; i < 4; i++) {
    int lecture = (digitalRead(PINS_IR[i]) == IR_OCCUPE) ? 1 : 0;
    if (lecture != lectureBrute[i]) {          // changement : on attend qu'il se stabilise
      lectureBrute[i] = lecture;
      changeDepuis[i] = millis();
    }
    if (lecture != etatPlace[i] && millis() - changeDepuis[i] > 1000) {
      etatPlace[i] = lecture;
      accueilAffiche = false;
      Serial.println(String(NOMS_PLACES[i]) + " : " + (lecture ? "occupee" : "libre"));
      if (!reseauDispo() || !ecrirePlace(i, lecture == 1)) placesAPublier = true;
    }
  }
}

void battement() {                             // signale toutes les 30 s que l'ESP32 est en ligne
  if (millis() - dernierBattement < 30000) return;
  dernierBattement = millis();
  publierEtat();
}

// ---------- Buzzer passif ----------
void bip(int ms, int freq = 2000) {
  long demi = 500000L / freq;
  long cycles = (long)ms * freq / 1000;
  for (long i = 0; i < cycles; i++) {
    digitalWrite(BUZZER, HIGH); delayMicroseconds(demi);
    digitalWrite(BUZZER, LOW);  delayMicroseconds(demi);
  }
}
void bipOk()    { bip(150, 2500); }
void bipRefus() { for (int i = 0; i < 3; i++) { bip(150, 800); delay(120); } }

// ---------- Capteur ultrasons et badge ----------
float distanceCm(int trig, int echo) {
  digitalWrite(trig, LOW);  delayMicroseconds(2);
  digitalWrite(trig, HIGH); delayMicroseconds(10);
  digitalWrite(trig, LOW);
  long d = pulseIn(echo, HIGH, 30000);
  return d == 0 ? -1 : d * 0.0343 / 2;
}

bool vehiculePresent(const Portail& p) {
  float d = distanceCm(p.trig, p.echo);
  return d > 0 && d < SEUIL_CM;
}

String lireUID(MFRC522& r) {
  if (!r.PICC_IsNewCardPresent() || !r.PICC_ReadCardSerial()) return "";
  String uid = "";
  for (byte i = 0; i < r.uid.size; i++) {
    if (r.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(r.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();
  r.PICC_HaltA();
  r.PCD_StopCrypto1();
  return uid;
}

// ---------- Logique d'un portail ----------
void initPortail(Portail& p, const char* nom, const char* lecteurId, int trig, int echo,
                 int pinServo, int angleFerme, int angleOuvert, MFRC522* lecteur) {
  p.nom = nom; p.lecteurId = lecteurId;
  p.trig = trig; p.echo = echo;
  p.angleFerme = angleFerme; p.angleOuvert = angleOuvert;
  p.lecteur = lecteur;
  pinMode(trig, OUTPUT);
  pinMode(echo, INPUT);
  p.servo.attach(pinServo);
  p.servo.write(angleFerme);
}

void ouvrirBarriere(Portail& p) {
  p.servo.write(p.angleOuvert);
  p.ouvert = true;
  p.ouvertDepuis = millis();
  p.libreDepuis = 0;
}

String marqueLocale(bool horsLigne) { return horsLigne ? String(",\"horsLigne\":true") : String(""); }

void refuser(Portail& p, const String& uid, const String& motif, bool horsLigne, const String& extra = "") {
  bipRefus();
  if (motif == "complet") message("Parking complet", "Desole", 4000);
  else                    message("Acces refuse", motif, 4000);
  logAcces(uid, "refus", motif, p.lecteurId, extra + marqueLocale(horsLigne));
  p.pauseJusqua = millis() + 1500;
}

void autoriserEntree(Portail& p, const String& uid, const String& place, bool horsLigne) {
  bipOk();
  ouvrirBarriere(p);
  message("Bienvenue", (place != "") ? "Place " + place : String("Acces autorise"), 4000);
  demarrerSejour(uid, place, horsLigne);
  logAcces(uid, "entree", (place != "") ? "reservation" : "ok", p.lecteurId, marqueLocale(horsLigne));
  if (place != "") {                          // la reservation est consommee
    ecrire("PATCH", "/reservations/" + uid, "{\"statut\":\"utilisee\"}");
    resasLocales.erase(uid);
    sauverResas();
    nbResa = resasLocales.size();
    accueilAffiche = false;
  }
}

void terminerSortie(Portail& p, const String& uid, const ResultatSortie& r, bool horsLigne) {
  String extra = ",\"paiement\":\"" + r.paiement + "\",\"montant\":" + String(r.montant, 2);
  if (r.dureeSec >= 0) extra += ",\"dureeSec\":" + String(r.dureeSec);
  extra += marqueLocale(horsLigne);

  if (r.autorise) {
    bipOk();
    ouvrirBarriere(p);
    if (r.paiement == "differe")  message("Paiement differe", formatMontant(r.montant) + " " + deviseTarif, 5000);
    else if (r.dureeSec >= 0)     message("Au revoir", "Duree " + formatDuree(r.dureeSec), 5000);
    else                          message("Au revoir", (r.paiement == "sans_sejour") ? "Sans entree" : "mode local", 4000);
    String motif = (r.paiement == "sans_sejour") ? "sans_entree" : (r.paiement == "differe" ? "differe" : "ok");
    logAcces(uid, "sortie", motif, p.lecteurId, extra);
    sejoursLocaux.erase(uid);
    sauverSejours();
    Serial.println("[sortie] autorisee : " + r.paiement + (horsLigne ? " (mode local)" : ""));
  } else {
    bipRefus();
    if (r.paiement == "impaye") message("A payer :", formatMontant(r.montant) + " " + deviseTarif, 8000);
    else                        message("Erreur reseau", "Reessayez", 4000);
    logAcces(uid, "refus", r.paiement, p.lecteurId, extra);
    p.pauseJusqua = millis() + 1500;
    Serial.println("[sortie] refusee : " + r.paiement);
  }
}

// Decision sans Internet, a partir des copies locales.
void traiterBadgeLocal(Portail& p, const String& uid, bool entree) {
  String statut = statutBadgeLocal(uid);
  Serial.println(String("[") + p.nom + "][local] UID : " + uid + " -> " + statut);
  if (statut != "actif") { refuser(p, uid, statut, true); return; }

  if (!entree) {
    message("Calcul en cours", "mode local", 15000);
    terminerSortie(p, uid, evaluerSortieLocale(uid, typeBadge), true);
    return;
  }
  auto resa = resasLocales.find(uid);
  String place = (resa != resasLocales.end()) ? resa->second : String("");
  if (place == "") {                          // pas de reservation : il faut une place non reservee
    nbResa = resasLocales.size();
    if (nbLibresDispo() <= 0) { refuser(p, uid, "complet", true); return; }
  }
  autoriserEntree(p, uid, place, true);
}

// Decision en ligne (Firebase fait foi) ; bascule en local a la moindre erreur reseau.
void traiterBadgeEnLigne(Portail& p, const String& uid, bool entree) {
  String statut = statutBadge(uid);
  if (statut == "erreur") { traiterBadgeLocal(p, uid, entree); return; }

  // ----- SORTIE d'un badge actif : calcul de la duree, du tarif et du paiement -----
  if (!entree && statut == "actif") {
    Serial.println("[sortie] UID : " + uid + " (type " + typeBadge + ") : calcul en cours");
    message("Calcul en cours", "Patientez...", 15000);
    ResultatSortie r = evaluerSortie(uid, typeBadge);
    if (r.paiement == "erreur") {             // connexion perdue pendant le calcul
      terminerSortie(p, uid, evaluerSortieLocale(uid, typeBadge), true);
      return;
    }
    terminerSortie(p, uid, r, false);
    return;
  }

  // ----- ENTREE : reservation et places disponibles -----
  String place = "";
  if (entree && statut == "actif") {
    String rep = dbGet("/reservations/" + uid);
    if (rep == "ERREUR") { traiterBadgeLocal(p, uid, entree); return; }
    if (rep.indexOf("\"statut\":\"active\"") >= 0) place = extraire(rep, "placeId");
    if (place == "") {                        // pas de reservation : il faut une place non reservee
      rafraichirResa();
      if (nbLibresDispo() <= 0) statut = "complet";
    }
  }

  String info = (place != "") ? String(" (reservation ") + place + ")" : String("");
  Serial.println(String("[") + p.nom + "] UID : " + uid + " -> " + statut + info);

  if (statut == "actif") autoriserEntree(p, uid, place, false);
  else                   refuser(p, uid, statut, false);
}

void traiterPortail(Portail& p) {
  // 1. Barriere ouverte : on surveille le passage du vehicule
  if (p.ouvert) {
    if (vehiculePresent(p)) p.libreDepuis = 0;
    else if (p.libreDepuis == 0) p.libreDepuis = millis();

    bool passe = (p.libreDepuis != 0 && millis() - p.libreDepuis > 2000);
    if (passe || millis() - p.ouvertDepuis > 20000) {
      p.servo.write(p.angleFerme);
      p.ouvert = false;
      Serial.println(String("Barriere ") + p.nom + " fermee");
    }
    return;
  }

  if (millis() < p.pauseJusqua) return;   // courte pause apres un refus

  // 2. Aucun vehicule
  if (!vehiculePresent(p)) {
    if (p.absentDepuis == 0) p.absentDepuis = millis();
    if (millis() - p.absentDepuis > 1000) p.vehiculeSignale = false;
    return;
  }
  p.absentDepuis = 0;

  // 3. Vehicule detecte : un seul bip par vehicule
  if (!p.vehiculeSignale) {
    p.vehiculeSignale = true;
    bip(100, 1500);
    Serial.println(String("Vehicule detecte (") + p.nom + ")");
    message("Presentez votre", "badge", 8000);
  }

  // 4. Lecture du badge, puis decision en ligne ou locale
  String uid = lireUID(*p.lecteur);
  if (uid == "") return;
  bool entree = (strcmp(p.nom, "entree") == 0);

  // Operations encore en attente : Firebase n'est pas a jour, on decide localement.
  // Firebase d'abord : avant les 10 min, on l'interroge meme pendant la pause entre deux essais.
  bool essayerFirebase = wifiOk() && jetonDispo() && nbAttente == 0 && (!modeLocal || !enPause());
  if (essayerFirebase) traiterBadgeEnLigne(p, uid, entree);
  else                                 traiterBadgeLocal(p, uid, entree);
}

// ---------- Taches reseau (quand les portails sont au repos) ----------
void tachesReseau() {
  static unsigned long dernierWifi = 0;
  if (!wifiOk()) {
    passerHorsLigne("Wi-Fi perdu");
    wl_status_t st = WiFi.status();
    if (millis() - dernierWifi > 30000 &&
        (st == WL_DISCONNECTED || st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL || st == WL_CONNECTION_LOST)) {
      dernierWifi = millis();
      WiFi.reconnect();
    }
    return;
  }
  if (!ntpLance) {                            // heure reelle, utile pour dater les passages hors ligne
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    ntpLance = true;
  }
  if (enPause()) return;
  if (!jetonDispo()) { passerHorsLigne("authentification en cours"); return; }   // compte pour les 10 min

  if (nbAttente > 0)   { synchroniser(); return; }
  if (placesAPublier)  { publierPlaces(); return; }
  if (derniereMajCache == 0 || millis() - derniereMajCache > MAJ_CACHE_MS) {
    derniereMajCache = millis();
    derniereMajResa = millis();
    rafraichirCaches();
    return;
  }
  if (millis() - derniereMajResa > MAJ_RESA_MS) {
    derniereMajResa = millis();
    rafraichirResa();
    return;
  }
  battement();
}

// ---------- Programme ----------
void setup() {
  Serial.begin(115200);
  pinMode(BUZZER, OUTPUT);
  pinMode(SS_ENTREE, OUTPUT); digitalWrite(SS_ENTREE, HIGH);   // les deux lecteurs desactives
  pinMode(SS_SORTIE, OUTPUT); digitalWrite(SS_SORTIE, HIGH);
  for (int i = 0; i < 4; i++) pinMode(PINS_IR[i], INPUT);

  Wire.begin(SDA_LCD, SCL_LCD);
  lcd.init();
  lcd.backlight();
  afficher("Demarrage...", "Memoire locale");

  // Memoire locale : copies de la base et operations en attente (conservees apres coupure)
  if (!LittleFS.begin(true)) Serial.println("LittleFS indisponible : pas de mode local persistant");
  Preferences prefs;
  prefs.begin("kivu", false);
  numeroDemarrage = prefs.getUInt("boot", 0) + 1;
  prefs.putUInt("boot", numeroDemarrage);
  prefs.end();
  chargerCaches();
  nbAttente = compterLignes(FICHIER_ATTENTE);
  nbRejets = compterLignes(FICHIER_REJETS);
  Serial.println("Operations en attente de synchronisation : " + String(nbAttente));

  initPortail(portailEntree, "entree", "rfid_entree", TRIG_ENTREE, ECHO_ENTREE,
              SERVO_ENTREE, ANGLE_FERME_ENTREE, ANGLE_OUVERT_ENTREE, &rfidEntree);
  initPortail(portailSortie, "sortie", "rfid_sortie", TRIG_SORTIE, ECHO_SORTIE,
              SERVO_SORTIE, ANGLE_FERME_SORTIE, ANGLE_OUVERT_SORTIE, &rfidSortie);

  SPI.begin(18, 19, 23);
  rfidEntree.PCD_Init();
  rfidSortie.PCD_Init();
  Serial.print("Lecteur entree - "); rfidEntree.PCD_DumpVersionToSerial();
  Serial.print("Lecteur sortie - "); rfidSortie.PCD_DumpVersionToSerial();

  // Wi-Fi : on attend au plus 10 s, puis le parking fonctionne en local en attendant le reseau
  client.setInsecure();  // le certificat n'est pas verifie : acceptable pour ce prototype
  client.setHandshakeTimeout(15);   // secondes : TLS lent sur un partage de connexion
  afficher("Demarrage...", "Connexion Wi-Fi");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  demarrerAuthentification();          // se connecte des que le Wi-Fi est la
  unsigned long debut = millis();
  while (!wifiOk() && millis() - debut < 10000) { delay(250); Serial.print("."); }

  if (wifiOk()) {
    Serial.println("\nWi-Fi OK");
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    ntpLance = true;
    // l'authentification continue en tache de fond : on ne l'attend pas plus de 0,85 s
    afficher("Demarrage...", "Connexion");
    unsigned long t = millis();
    while (!jetonDispo() && millis() - t < ATTENTE_AUTH_MAX_MS) delay(20);
    if (jetonDispo()) {
      marquerEnLigne();
      if (nbAttente == 0) {
        afficher("Demarrage...", "Copie locale");
        rafraichirCaches();
        derniereMajCache = derniereMajResa = millis();
      }
    } else {
      Serial.println("Authentification pas encore terminee : demarrage en local, connexion en arriere-plan");
    }
  } else {
    Serial.println("\nPas de Wi-Fi : demarrage en mode local");
    afficher("Pas de Wi-Fi", "Nouvel essai...");
    passerHorsLigne("pas de Wi-Fi");
    delay(1500);
  }

  nbResa = resasLocales.size();
  Serial.println("Reservations actives : " + String(nbResa));
  bipOk();
  Serial.println(jetonDispo() && echecDepuis == 0 ? "Systeme pret (en ligne)" : "Systeme pret (Firebase en attente, mode local apres 10 min)");
}

void loop() {
  majPlaces();
  traiterPortail(portailEntree);
  traiterPortail(portailSortie);

  // Synchronisation, copies locales et battement : seulement quand les portails sont au repos
  bool repos = !portailEntree.vehiculeSignale && !portailSortie.vehiculeSignale &&
               !portailEntree.ouvert && !portailSortie.ouvert;
  if (repos) tachesReseau();

  if (!accueilAffiche && millis() > messageJusqua) afficherAccueil();
  delay(100);
}
