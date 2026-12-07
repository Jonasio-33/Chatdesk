# ChatDesk

Client de bureau Windows minimal pour un service de chat web (ChatGPT par
défaut). L'application est une fenêtre native Win32 qui héberge le moteur
**WebView2** déjà présent dans Windows : aucun navigateur n'est embarqué, le
programme pèse moins d'un mégaoctet et chaque site garde sa session.

## Fonctionnalités

- Fenêtre native avec icône de notification (tray) et menu contextuel complet.
- Instance unique : relancer l'exe réaffiche la fenêtre existante.
- Sessions persistantes, un dossier de profil par site (ou un profil nommé).
- Micro, caméra et notifications accordés uniquement à l'origine exacte du site
  configuré, avec confirmation utilisateur pour micro/caméra.
- Notifications HTML5 du site affichées en toast Windows.
- Popups réelles (connexion « Continuer avec... », visionneuses) dans la même
  session.
- Bloqueur de publicités : domaines connus + `adblock.txt` optionnel.
- Suspension de la page (économie CPU/données) et reprise.
- Zoom, taille et position de la fenêtre mémorisés.
- Journal texte rotatif (1 Mo) dans `%LOCALAPPDATA%\ChatDesk\logs`.

## Prérequis

| Usage | Prérequis |
| --- | --- |
| Exécution | Windows 10/11 x64 + runtime **Microsoft Edge WebView2** (installé par défaut sur Windows 11 et la plupart des Windows 10 récents ; sinon voir https://developer.microsoft.com/microsoft-edge/webview2/) |
| Compilation | MinGW-w64 **x64** fournissant `g++.exe` et `windres.exe` (Code::Blocks avec MinGW, MSYS2 `mingw64`, ou winlibs) |
| Icône | Python 3, uniquement si `src\app.ico` est absent |

## Compilation

```bat
build.bat
```

Le script cherche le compilateur dans `%CHATDESK_MINGW%`, `%MINGW%`, les
dossiers d'installation usuels (Code::Blocks, MSYS2, C:\mingw64...) puis dans le
`PATH`. Pour imposer un toolchain :

```bat
set CHATDESK_MINGW=C:\msys64\mingw64\bin
build.bat
```

Autres options :

- `build.bat --clean` supprime `build\` avant de compiler.
- Les fichiers `config.ini`, `adblock.txt` et `WebView2Loader.dll` sont recopiés
  dans `build\` à chaque compilation.

Résultat : `build\ChatDesk.exe` + `build\WebView2Loader.dll` + `build\config.ini`
(+ `build\adblock.txt`). Le dossier `build\` est autonome et peut être copié tel
quel sur une autre machine (le runtime WebView2 doit y être présent).

## Utilisation

- La croix masque la fenêtre dans la zone de notification (`close_to_tray=1`) ;
  pour quitter vraiment, utiliser « Quitter » dans le menu du tray.
- `Ctrl+Alt+C` : afficher / masquer la fenêtre.
- `Ctrl+Alt+S` : suspendre / reprendre la page.
- Menu du tray : profil, bloqueur de publicités, rechargement, ouverture dans le
  navigateur, zoom, réglages, quitter.
- « Réglages... » modifie l'URL, le titre, le profil, le zoom et les
  autorisations sans éditer le fichier ini.

## Configuration (`config.ini`)

Le fichier est lu au démarrage ; l'application le crée s'il est absent. Il est
cherché à côté de l'exe, puis dans `%LOCALAPPDATA%\ChatDesk\` si le dossier de
l'exe n'est pas accessible en écriture (Program Files). Relancer l'application
après une modification manuelle.

| Clé | Défaut | Description |
| --- | --- | --- |
| `url` | `https://chatgpt.com/` | Service affiché (http/https uniquement). |
| `title` | `ChatDesk` | Titre de la fenêtre. |
| `close_to_tray` | `1` | `1` = la croix masque dans le tray, `0` = quitte. |
| `user_agent` | `auto` | `auto` (se présente comme Edge), `mobile` (Chrome Android, versions légères des sites), `default` (empreinte WebView2) ou texte exact. |
| `profile` | *(vide)* | Nom du dossier de session ; vide = un profil par site. |
| `allow_microphone` | `1` | Autorise le micro pour l'origine exacte du site. |
| `allow_camera` | `1` | Autorise la caméra pour l'origine exacte du site. |
| `allow_notifications` | `1` | Autorise les notifications du site. |
| `permission_prompt` | `1` | Demande confirmation avant micro/caméra. |
| `adblock` | `1` | Active le bloqueur (intégré + `adblock.txt`). |

## Profils et sessions

Les données de session sont stockées dans
`%LOCALAPPDATA%\ChatDesk\profiles\<site>` (ex. `chatgpt.com`). Un profil nommé
(`profile=chatgpt-perso`) permet de garder plusieurs comptes et de changer
d'URL sans perdre la session. Le menu du tray et les réglages permettent de
basculer de profil ; le changement recrée la vue WebView.

## Bloqueur de publicités

Le filtre combine une liste interne (régies publicitaires connues) et le fichier
optionnel `adblock.txt`, cherché à côté de l'exe puis dans
`%LOCALAPPDATA%\ChatDesk\`. Format : une règle par ligne, `#`, `;` ou `!` en
début de ligne pour les commentaires, `domaine.com` (domaine et sous-domaines),
`/motif/` (sous-chaîne d'URL) ou `||domaine^`. Le site configuré n'est jamais
bloqué.

## Fichiers et dossiers

| Chemin | Contenu |
| --- | --- |
| `build\ChatDesk.exe` | Application compilée. |
| `build\WebView2Loader.dll` | Chargeur WebView2 (obligatoire à côté de l'exe). |
| `build\config.ini` | Configuration utilisée par l'exe. |
| `%LOCALAPPDATA%\ChatDesk\profiles\` | Sessions/cookies par site. |
| `%APPDATA%\ChatDesk\state.ini` | Zoom, position, taille, toujours au premier plan. |
| `%LOCALAPPDATA%\ChatDesk\logs\chatdesk.log` | Journal (rotation : `chatdesk.log.1`). |
| `%LOCALAPPDATA%\ChatDesk\config.ini` | Configuration de repli si l'exe est en lecture seule. |

## Démarrage et fiabilité

- Si `WebView2Loader.dll` est absent ou si le runtime WebView2 n'est pas
  installé, un message explicite s'affiche au lancement.
- Un plantage répété du moteur (plus de 3 fois en une minute) ou un arrêt du
  processus navigateur ferme proprement l'application.
- Le journal ne contient jamais d'URL complète : seules les origines sont
  écrites, pour ne pas laisser de jetons OAuth dans un fichier.

## Limites connues

- Le runtime WebView2 est indispensable ; l'application ne l'embarque pas.
- Le dialogue « Enregistrer sous » des téléchargements nécessite
  `ICoreWebView2_4` (runtime 94+). Sur un runtime plus ancien, WebView2 reprend
  son comportement par défaut (téléchargement dans le dossier de téléchargement,
  sans interface).
- Les toasts de notification nécessitent `ICoreWebView2_24` (runtime 2024+).
- L'interface est en français et les libellés sont codés en dur.

## Licence

Aucune licence n'est encore définie pour ce projet.
