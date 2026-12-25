# morfMonitor

*Lire dans une autre langue : [English](README.md) · **Français** (ce document).*

[![Version](https://img.shields.io/badge/version-0.28.10-blue)](CHANGELOG.md)
![C++](https://img.shields.io/badge/C%2B%2B-17-00599C?logo=cplusplus)
![Qt](https://img.shields.io/badge/Qt-6-41CD52?logo=qt)
![Build](https://img.shields.io/badge/CMake-3.21+-064F8C?logo=cmake)
![License](https://img.shields.io/badge/License-GPL--3.0--only-blue)

**morfMonitor - la source unique de vérité sur l'état d'une machine.**

Il collecte les informations système, les tient à jour, et les expose en JSON.
C'est tout. **Il n'affiche rien.**

L'objectif : plus aucune application de l'écosystème morfSystem ne doit
interroger le système d'exploitation elle-même. Toutes lisent morfMonitor.

## Pourquoi

morfDashboard collectait lui-même ses informations : `psutil`, `systemctl`,
`/proc`, commandes shell, sondes réseau, écoute morfBeacon. Cette logique était
soudée à son interface graphique.

Conséquence : une deuxième interface (dashboard web, application Qt, ESP32…)
aurait dû tout réimplémenter, avec la certitude que les deux finiraient par
diverger. En déplaçant la collecte dans un service, plusieurs interfaces
affichent les mêmes données sans dupliquer une ligne.

## Ce qu'il expose

| Route | Contenu |
|---|---|
| `GET /api/system` | nom d'hôte, OS, noyau, architecture, modèle, uptime, heure de démarrage |
| `GET /api/resources` | CPU (%, fréquence), charge, mémoire, swap, disque, températures, bridage |
| `GET /api/network` | interfaces, IPv4, IPv6, adresse MAC, état |
| `GET /api/services` | services systemd (avec leur consommation CPU/mémoire), sondes réseau, applications découvertes par morfBeacon |
| `GET /api/reboot` | cause du dernier redémarrage, avec son degré de confiance |
| `GET /api/config` | configuration effective (ce qui est supervisé) |
| `GET /api/all` | tout, en une seule requête |
| `GET /api/events` | journal d'événements récent, fenêtre 24 h (contrat `morfhistory/1`) |
| `GET /api/stats/daily` · `/quarterly` · `/annual` · `/life` | agrégats de supervision : incidents, indisponibilité, disponibilité dans le temps |
| `GET /api/health/history?service=` | historique de santé sur 48 h par service (uptime, heap), relevé à chaque `/status` |
| `GET /api/logs?source=&limit=` | lignes de logs UDP captées des ESP32 (anneau en RAM, ~400 lignes par source) |
| `GET /api/logs/download?source=` · `GET /api/logs/diagnostic?source=` | les mêmes logs en fichier texte, et le bilan diagnostic d'un équipement (constantes + historique de santé + logs) |
| `POST /api/updates` · `GET /api/updates/<id>` | lancer une mise à jour, puis suivre son opération (relayé à l'agent morfUpdate local) |
| `POST /api/versions/check` | rafraîchir tout de suite le cache « dernière release » sans attendre son TTL |
| `POST /api/restart` | relancer un service de la liste blanche (relayé à morfUpdate, suivi via `/api/updates/<id>`) |
| `POST /api/machines/forget` | oublier une machine apprise par le registre beacon (`{"host": "..."}`) |

**Mémoire temporelle (`morfhistory/1`).** Au-delà du « maintenant », morfMonitor
garde la mémoire de ce qu'il observe : il transforme les changements d'état qu'il
détecte déjà (cycle de vie systemd, fraîcheur du beacon, le croisement « bloqué »)
en événements structurés, conserve 24 h d'événements bruts, les regroupe en
*épisodes* d'indisponibilité (c'est l'épisode qui porte la durée, si bien qu'un
crash suivi d'une perte de heartbeat reste un seul incident), et consolide des
agrégats permanents jour/trimestre/année plus une table de vie. Il est propriétaire
de cette mémoire ; morfAnalytics la lit. Le stockage vit sous le dossier d'état du
service, en écriture atomique.

S'y ajoutent les routes du socle : `GET /status` (compatible morfBeacon),
`/healthz`, `/modules`.

L'API est volontairement indépendante de toute interface : elle sert aussi bien
un écran TFT, un navigateur, une application Qt qu'un ESP32.

### Un exemple

```sh
curl http://localhost:8790/api/resources
```

```json
{
  "cpu_percent": 3.2,
  "cpu_freq_mhz": 1800,
  "load": [2.87, 2.29, 1.11],
  "memory": { "total_b": 948654080, "available_b": 684109824, "percent": 27.9 },
  "disk": { "mount": "/", "percent": 13.1, "free_b": 91773427712 },
  "temperature": { "cpu_c": 36, "gpu_c": 36 },
  "throttling": { "raw": 0, "undervoltage_now": false, "throttled_now": false }
}
```

`throttling` mérite un mot : ce sont les bits de bridage du Raspberry Pi
(sous-tension, limite thermique). C'est le diagnostic le plus utile d'un Pi
instable, et il n'apparaît nulle part ailleurs.

### La consommation par service

Connaître la charge globale du Pi ne dit pas *qui* la produit. Chaque service
systemd actif porte donc, dans `/api/services`, un bloc `resources` mesuré sur
son **cgroup complet** (pas seulement son processus principal) :

```json
{
  "unit": "morfphoto",
  "state": "active",
  "resources": {
    "cpu_percent": 3.2,
    "cpu_time_usec": 763000000,
    "memory_bytes": 88709530,
    "memory_source": "cgroup",
    "tasks": 4
  }
}
```

`cpu_percent` est le taux instantané (il peut dépasser 100 % sur plusieurs
cœurs) ; `cpu_time_usec` est le temps CPU cumulé depuis le démarrage, un
compteur stable que morfAnalytics historisera. Un service **arrêté** n'expose
aucun bloc `resources` : « inactif, non applicable » n'est pas « actif, à zéro ».
morfMonitor observe et expose l'instant présent ; l'évolution dans le temps
appartient à morfAnalytics.

`memory_source` dit d'où vient `memory_bytes` : `cgroup` quand systemd fournit
la mesure (`memory.current`, la plus juste), ou `pss_sum` en repli. Ce repli
existe parce que Raspberry Pi OS démarre par défaut avec le contrôleur cgroup
`memory` désactivé (`cgroup_disable=memory`) : systemd ne peut alors pas donner
la mémoire, et morfMonitor somme le PSS des processus du service. Pour obtenir la
mesure `cgroup`, plus précise, activer le contrôleur : retirer
`cgroup_disable=memory` (et ajouter `cgroup_enable=memory`) dans
`/boot/firmware/cmdline.txt`, puis redémarrer.

## Interface Web

morfMonitor sert une interface Web à la racine, **sur le même port que l'API**.

Ce n'est pas un second service, ni une seconde collecte : c'est une **seconde
vue des mêmes données**. La page est servie comme des fichiers inertes - aucun
gabarit, aucune valeur injectée côté serveur - et interroge `/api/all`,
`/status` et `/api/config` exactement comme n'importe quel autre client.
morfDashboard et le navigateur lisent les mêmes routes.

| Page | Question à laquelle elle répond |
|---|---|
| État général | Identité de la machine, uptime, santé du service, résumé des anomalies |
| Ressources | CPU, mémoire, charge, swap, stockage, températures, **bridage** |
| Réseau | Interfaces, IPv4/IPv6, MAC, état du lien |
| Services morfSystem | Unités systemd (dont morfUpdate, sans bouton d'auto-mise à jour), carte « Outils du parc » (Packages, Tools : clones git, avec bouton), sondes, versions, bouton **Mettre à jour** (délègue à morfUpdate sur 127.0.0.1 ; le projet envoyé est le dépôt GitHub, pas le libellé). Voir la notice TESTER-MISE-A-JOUR-LOCALE du dépôt morfSystem. |
| Écosystème | Services découverts par morfBeacon, version, dernier heartbeat et lien vers l'interface Web qu'ils déclarent ; carte en lecture seule « Bibliothèques embarquées » (Beacon, Deploy : version compilée dans ce morfMonitor, alignée à la mise à jour des projets qui les embarquent) |
| Diagnostic | Anomalies détectées, cause du dernier redémarrage, configuration partagée |

Les deux interfaces répondent à des questions différentes, et c'est pourquoi
les deux existent :

> L'écran OLED répond à **« est-ce que tout va bien ? »**. L'interface Web
> répond à **« pourquoi ? »**, et donne accès à tout ce qu'il faut pour
> diagnostiquer.

Mettre `"web_enabled": false` ne sert plus que les routes JSON.

**Ce que l'interface ne fait pas.** Elle n'écrase jamais un état par une
approximation : une unité désactivée n'est pas affichée « arrêtée », une sonde
en attente pendant le délai de grâce n'est pas affichée « injoignable », et une
métrique absente de la plateforme est nommée comme telle plutôt que montrée
à zéro. Une case vide se lit comme une mesure ; une absence de mesure doit se
dire.

**Exposition.** L'interface hérite de `bind_address`, à `0.0.0.0` par défaut,
donc toutes les interfaces réseau de la machine. Sur un poste multi-domicilié
ou exposé, indiquer l'adresse du LAN. Il n'y a aucune authentification : le
modèle de confiance est le réseau local, conformément au principe de
l'écosystème.

La page Diagnostic n'expose **délibérément aucun visualiseur journald**. Montrer
les journaux système de la machine élargirait le profil d'exposition bien au-delà
de métriques : une ligne de log peut citer des chemins, des valeurs de
configuration et, dans un message d'erreur, des identifiants manipulés par
d'autres services. Seule exception, les **équipements ESP32** (MeteoHub, la
sonde) : leurs logs UDP (port 5005) circulent déjà en clair sur le LAN.
morfMonitor en garde les ~400 dernières lignes par équipement, en RAM seulement,
et la page Diagnostic les affiche à côté du bloc santé de chacun (heap libre, plus
grand bloc, uptime). Rien n'est écrit sur disque.

## Le système ne fait pas ce que j'attends

Presque toutes les surprises viennent du **même malentendu** : le service ne lit
jamais les fichiers du dépôt. Il lit ceux qui ont été **déployés**.

```
    config/morfmonitor.json   ──déploiement──>   /etc/morfsystem/morfmonitor/morfmonitor.json   ← lu (config propre)
    /etc/morfsystem/morfsystem.json   ← lu (config partagée du parc, propriété de `config.py shared`)
```

morfMonitor ne déploie **que sa propre** `morfmonitor.json`. Le fichier partagé
`morfsystem.json` ne lui appartient pas : il a un propriétaire unique, morfTools
`config.py shared`. `morf install` le provisionne automatiquement avant
d'enregistrer morfMonitor (qui le déclare prérequis via `requires_shared_config`).

Modifier un fichier du dépôt ne change **rien** tant que
`./service.py config push --force` n'a pas été lancé. C'est la cause la plus fréquente de « j'ai pourtant corrigé ça ».

| Ce que je constate | Pourquoi | Quoi faire |
|---|---|---|
| J'ai modifié un fichier de `config/` et rien ne change | Le service lit `/etc` | `./service.py config push --force` |
| Toutes les routes `/api/` répondent **503** | Aucun module de type `monitor` déclaré | `./scripts/linux/config-tool.sh check` |
| Les listes services / sondes / applications sont **vides** | la config partagée `morfsystem.json` n'est pas installée | `./config.py shared install` (depuis le clone morfTools) |
| J'ai ajouté une entrée à `systemd_services` ou `beacon_apps`, elle n'apparaît pas | `update` ajoute les **clés**, jamais les **entrées de liste** | `./config.py shared apply` depuis morfTools (il écrase) |
| J'ai édité le `.example.json`, c'est l'autre qui part | Le fichier **réel** est prioritaire | Éditer `config/morfsystem.json` |
| Une application est en **anomalie permanente** | `enabled: true` sur une application lancée par intermittence | La passer à `false` |
| Une application affiche **« désactivé »** | `enabled: false` | La passer à `true` si son absence doit alerter |
| Un équipement ne remonte pas dans **Écosystème** | Il n'émet pas de heartbeat, ou la diffusion UDP est filtrée | `python3 tools/check-protocol.py` depuis morfBeacon |
| Un service **arrêté** n'a levé aucune alerte | Il n'était pas **déclaré** : il n'a été promis à personne | L'ajouter à `beacon_apps` avec `enabled: true` |

### Les deux règles à retenir

**Déclarer, c'est s'attendre.** Une application dans `beacon_apps` avec
`enabled: true` est *attendue* : son absence devient une anomalie, en rouge, sur
l'écran et dans le diagnostic. Une application non déclarée qui s'arrête ne
déclenche rien - personne n'avait dit qu'elle devait tourner. Réservez `true` à
ce qui tourne en permanence.

**Le fichier réel gagne sur l'exemple.** `install`, `update` et `deploy`
utilisent `config/morfsystem.json` s'il existe, `config/morfsystem.example.json`
sinon. Les exemples contiennent une configuration complète et fonctionnelle : si
elle vous convient, ne créez pas de fichier réel. Si vous en créez un, c'est
**lui** qui sera déployé, et l'exemple cessera d'être consulté.

## Configuration partagée

morfMonitor et morfDashboard **lisent** le même fichier :
`/etc/morfsystem/morfsystem.json` (voir `config/morfsystem.example.json`).

C'est la source unique de vérité des composants supervisés. Ajouter un service,
une sonde ou une application ne demande **que** d'éditer ce fichier - aucune
modification de code, dans aucun des deux programmes.

Le format est du JSON, et non un fichier Python ou un en-tête C++, précisément
pour qu'aucun des deux langages ne soit privilégié.

**Propriété.** Ce fichier a un propriétaire unique : morfTools `config.py shared`
(`install`, `merge`, `apply`), dont la source est `config/morfsystem.example.json`
dans ce clone. morfMonitor et morfDashboard en sont **consommateurs** - ils ne le
déploient jamais. morfMonitor le déclare prérequis (`requires_shared_config` dans
`service.json`) : morfdeploy refuse d'enregistrer le service tant que le fichier
n'existe pas, et `morf install` lance `config.py shared merge` d'abord, si bien
qu'une install à blanc marche du premier coup. morfMonitor tourne malgré tout sans
lui (listes de supervision vides plutôt qu'une panne) : c'est un contrat d'install,
pas une dépendance d'exécution.

Il remplace les listes `SERVICE_LABELS`, `NETWORK_SERVICES` et `BEACON_APPS`
autrefois codées dans le Dashboard.

### Découverte

`GET /api/services` liste aussi les applications **entendues mais non
déclarées**, marquées `"declared": false`. Brancher un nouveau service et le voir
apparaître indique exactement quoi ajouter à la configuration.

## Cause du redémarrage

Tous les redémarrages ne se valent pas : une coupure de courant n'appelle pas la
même réaction qu'une mise à jour. morfMonitor croise plusieurs indices - traces
d'arrêt dans le journal du démarrage précédent, journal de paquets, traces de
panique noyau ou de chien de garde - pour distinguer :

| Cause | Signification |
|---|---|
| `user_requested` | Redémarrage demandé (`reboot`, `systemctl reboot`) |
| `update` | Redémarrage après mise à jour de paquets |
| `power_loss` | Coupure d'alimentation |
| `kernel_panic` | Plantage système |
| `watchdog` | Chien de garde matériel ou logiciel |
| `clean_boot` | Démarrage normal après extinction propre |
| `unknown` | Indéterminable |

**La détermination est faillible par nature** : il n'existe aucune source unique
et fiable. Chaque réponse porte donc un champ `confidence` et un champ
`evidence` décrivant l'indice retenu. Quand rien ne tranche, morfMonitor répond
`unknown` - une réponse honnête, contrairement à un « démarrage normal » affirmé
par défaut, qui masquerait une coupure.

## Mode dégradé du Dashboard

morfDashboard privilégie morfMonitor, mais **ne dépend pas** de lui : un
écran de supervision qui s'éteint parce que le superviseur est arrêté est un
contresens.

Si morfMonitor est arrêté, en cours de démarrage ou injoignable, le Dashboard
reprend automatiquement sa collecte locale. Il revient tout aussi
automatiquement au mode normal dès que le service répond - **aucun redémarrage
n'est nécessaire**, ce qui compte, puisque c'est pendant un incident qu'on
regarde l'écran.

Le champ `source` de `get_system_info()` vaut `morfMonitor` ou `local`, ce qui
permet d'afficher discrètement l'origine des données.

## Compiler

Nécessite **Qt 6** (Core, Network). morfBeacon est vendoré.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Lancer

```sh
./build/service/morfmonitor --config config/morfmonitor.example.json
curl http://127.0.0.1:8790/api/all
```

## Installer en service

```sh
# Toutes plateformes : Linux, Windows, Raspberry Pi
sudo ./service.py install      # compile si besoin, installe, demarre
sudo ./service.py update       # recompile, remplace le binaire, redemarre
sudo ./service.py uninstall    # desinscrit, en conservant votre configuration
./service.py status            # ce que le systeme en dit
```

Un seul point d'entree partout. Ce qu'est ce service - son nom, son dossier,
ses configurations - est declare dans `service.json` a cote. Les quatre etapes
d'installation vivent une seule fois pour tout le parc ; seul le gestionnaire
de services change selon la plateforme.

Le seul outil qui garde deux versions (`scripts/linux/` et `scripts/windows/`) est
`config-tool`. L'ancien `deploy-config` a été retiré : `service.py config push
--force` le remplace sur toutes les plateformes.

Les mêmes gestes sous Linux et sous Windows :

| Tâche | Linux | Windows |
|---|---|---|
| Installer | `service.py install` | `service.py install` |
| Mettre à jour | `service.py update` | `service.py update` |
| Déployer la config du dépôt | `service.py config push --force` | `service.py config push --force` |
| Gérer la config déployée | `config-tool.sh` | `config-tool.ps1` |

La logique JSON reste en Python (`merge-config.py`, `check-config.py`),
appelée telle quelle des deux côtés : c'est le seul des trois langages de
l'écosystème qui tourne à l'identique sous Windows, Linux et Raspberry Pi.
La réécrire en Bash **et** en PowerShell donnerait deux implémentations libres
de diverger, à propos du fichier qui décide si le service fonctionne.

## Déployer les configurations

Il y a **deux fichiers**, et ils ont **deux propriétaires différents** :

| Fichier du dépôt | Destination | Propriétaire (qui le pose) | Lu par |
|---|---|---|---|
| `config/morfmonitor.json` | `/etc/morfsystem/morfmonitor/` | l'install de morfMonitor (`service.py` / `morf install`) | morfMonitor |
| `config/morfsystem.example.json` | `/etc/morfsystem/morfsystem.json` | morfTools `config.py shared` **uniquement** | morfMonitor **et** morfDashboard |

La config propre de morfMonitor est posée à l'installation du service. Le fichier
**partagé** du parc est installé séparément par son propriétaire unique :

```sh
# depuis le clone morfTools
./config.py shared install     # première installation (écrase depuis le clone)
./config.py shared merge       # mise à niveau non destructive : ajoute les clés, garde les valeurs locales
```

`morf install` lance l'étape `merge` automatiquement avant d'enregistrer
morfMonitor : sur une machine neuve, inutile de la lancer à la main. La source est
votre fichier réel (`config/morfsystem.json`) s'il existe dans le clone, sinon
l'exemple.

### Les autres outils, et quand ils servent

`config push --force` **écrase** (après une sauvegarde datée). Ce n'est pas
toujours ce qu'on veut :

| Besoin | Outil |
|---|---|
| Pousser ma config propre telle quelle | `./service.py config push --force` ← le cas courant |
| Pousser le `morfsystem.json` partagé tel quel | `./config.py shared apply` (morfTools) |
| Ajouter les clés nouvelles **sans** toucher à mes réglages | `service.py update` |
| Savoir pourquoi le service ne collecte rien | `config-tool.sh check` |
| Comparer déployé et dépôt | `config-tool.sh diff` |

**`install`, `update` et `config push` suivent la même règle de source** : votre
fichier réel s'il existe, l'exemple sinon.

`install` ne remplace jamais un fichier existant : il ne pose que ce qui manque.

**Une limite à connaître** : `update` ajoute les **clés** nouvelles, jamais les
**entrées de liste**. Un service ajouté à `systemd_services` ou une application
ajoutée à `beacon_apps` n'arrivera donc pas par `update` - ce serait activer une
surveillance que vous n'avez pas demandée. Pour les récupérer, pousser le fichier
(`config push --force` pour la config du service, `config.py shared apply` pour la
config partagée) : les deux écrasent.

## Philosophie

morfMonitor collecte, supervise, centralise, maintient et expose. Il n'affiche
rien. Toutes les interfaces graphiques deviennent de simples consommateurs de
son API.

## Intégration continue

Des workflows GitHub Actions vivent dans `.github/workflows/` (générés par le script morfTools
`gen-ci-workflows.py`) :

- **`ci.yml`** : à chaque push sur une branche (donc au merge vers `main`), sur un tag `v*` dont
  le commit n'a pas encore de run réussi, et sur les pull requests de forks, compile et lance les tests sous
  Ubuntu 24.04 (Qt 6.4), Linux arm64 et Windows (MSYS2 UCRT64). Les changements de documentation seule l'ignorent et un run périmé est annulé
  par un commit plus récent.
- **`packages.yml`** : sur les mêmes déclencheurs ou en lancement manuel (*Actions > Packages >
  Run workflow*), construit le `.deb` amd64, le `.deb` arm64 et les paquets Windows. Les paquets sont des artefacts du workflow conservés
  14 jours ; les releases sont publiées par l'outillage morfSystem, qui télécharge les paquets du run
  du commit publié et ne les compile jamais en local.

## Licence

GPL-3.0-only - © 2026 morfredus (Frédéric Biron).
