[README .md](https://github.com/user-attachments/files/35556053/README.md)
# ocsh : un mini-shell en C

Projet de Systèmes d'Exploitation -- UIR/ESIN.

`ocsh` est un interpréteur de commandes écrit en C, sans aucune bibliothèque externe
(pas de readline). Il appelle directement les appels système du noyau : `fork`,
`execvp`, `waitpid`, `pipe`, `dup2`, `open`, `chdir`, `sigaction`.

```
ocsh:alice@pc:~/projet> list -> wc -l
12
ocsh:alice@pc:~/projet> say bonjour > f.txt
ocsh:alice@pc:~/projet> show f.txt
bonjour
```

## Sommaire

- [Installation](#installation)
- [Utilisation](#utilisation)
- [Commandes](#commandes)
- [Syntaxe](#syntaxe)
- [Scripts](#scripts)
- [Édition de la ligne](#édition-de-la-ligne)
- [Couleurs](#couleurs)
- [Structure du code](#structure-du-code)
- [Concepts à couvrir à l'oral](#concepts-à-couvrir-à-loral)
- [Limites connues](#limites-connues)

## Installation

Prérequis : un système Linux (ou macOS), `gcc` et `make`.

```sh
sudo apt install build-essential   # Ubuntu / Debian, si besoin
make                               # produit ./ocsh
```

Sans `make` :

```sh
gcc -Wall -Wextra -o ocsh ocsh.c
```

| Cible | Rôle |
|---|---|
| `make` | compile `ocsh.c` en `./ocsh` |
| `make run` | compile si nécessaire, puis lance le shell |
| `make clean` | supprime l'exécutable |

## Utilisation

```sh
./ocsh                  # mode interactif
./ocsh script.ocs       # exécute un script
./ocsh -c "list -> wc -l"   # exécute une seule commande
```

Au démarrage en mode interactif, le fichier `~/.ocshrc` est chargé s'il existe
(pratique pour y mettre des alias et des variables).

## Commandes

ocsh ne connaît que ses propres noms : les noms bash (`ls`, `cat`, `cd`, `|`...) sont
refusés avec un message qui indique le bon nom.

| bash | ocsh | | bash | ocsh |
|---|---|---|---|---|
| `cd` | `go` | | `ls` | `list` |
| `exit` | `quit` | | `cat` | `show` |
| `pwd` | `path` | | `cp` | `copy` |
| `echo` | `say` | | `mv` | `move` |
| `help` | `info` | | `rm` | `del` |
| `history` | `past` | | `mkdir` | `newdir` |
| pipe `\|` | pipe `->` | | `touch` | `newfile` |

Builtins en plus :

| Commande | Rôle |
|---|---|
| `osinfo` | affiche `Systèmes d'Exploitation -- UIR/ESIN` |
| `export V[=val]` | exporte une variable vers les processus fils |
| `unset V` | supprime une variable |
| `alias n=cmd` | définit un alias (`alias` seul les liste) |
| `jobs` | liste les processus en arrière-plan |
| `source f` ou `. f` | exécute un script dans le shell courant |

L'aide d'une commande se demande avec `--info` (et non `--help`) : `list --info`,
`go --info`. La commande `info` affiche l'aide générale.

## Syntaxe

| Fonctionnalité | Exemple |
|---|---|
| Pipe `->` (chaîne de plusieurs commandes) | `list -> sort -> head -n 3` |
| Redirection de sortie | `say salut > f.txt` |
| Ajout en fin de fichier | `say suite >> f.txt` |
| Redirection d'entrée | `sort < f.txt` |
| Arrière-plan | `sleep 10 &` |
| Variables | `NOM=ocsh`, puis `say $NOM` ou `say ${NOM}` |
| Variables spéciales | `$?` (dernier statut), `$!` (dernier PID en arrière-plan), `$$` (PID du shell) |
| Substitution de commande | `say $(path)` ou `` say `path` `` |
| Guillemets et échappement | `say "a b"`, `say 'a $b'`, `say a\ b` |
| Commentaires | `# ceci est ignoré` |
| Historique | `past`, `!!` (dernière commande), `!3` (commande n°3) |

## Scripts

Un script (`.ocs`) contient une commande par ligne, avec `if`, `for` et `while` :

```sh
# exemple.ocs
for f in a.txt b.txt c.txt; do
    newfile $f
done

if show a.txt
then
    say "a.txt existe"
else
    say "a.txt manque"
fi

N=0
while test $N -lt 3; do
    say "tour $N"
    N=$(say 1)
done
```

Lancement : `./ocsh exemple.ocs`.

## Édition de la ligne

L'éditeur est écrit à la main avec `termios` (mode brut du terminal).

| Touche | Action |
|---|---|
| Flèches gauche / droite | déplacer le curseur |
| Flèches haut / bas | parcourir l'historique |
| Tab | complétion (commandes en début de ligne ou après `->`, sinon fichiers et dossiers) |
| Retour arrière, Suppr | effacer un caractère |
| Ctrl-A / Ctrl-E | début / fin de ligne |
| Ctrl-K / Ctrl-U | effacer jusqu'à la fin / jusqu'au début |
| Ctrl-W | effacer le mot précédent |
| Ctrl-L | effacer l'écran |
| Ctrl-C | annuler la ligne en cours |
| Ctrl-D | quitter (sur ligne vide) |

Copier / coller est géré par le terminal, pas par le shell. Dans le terminal Ubuntu :
**Ctrl+Shift+C** et **Ctrl+Shift+V** (Ctrl+C envoie le signal SIGINT).

## Couleurs

Le prompt a la forme `ocsh:utilisateur@machine:répertoire> `.

- `utilisateur@machine` en **vert**, le répertoire courant en **bleu** (`~` remplace le
  dossier personnel).
- `list` colore ses résultats (les dossiers en bleu, comme `ls`).
- Dans la liste des choix de la complétion Tab, les dossiers sont en bleu.

Les couleurs ne sont actives que si l'entrée et la sortie sont des terminaux. Elles
sont donc absentes dans les pipes, les redirections et les scripts. Pour les couper
complètement : `NO_COLOR=1 ./ocsh`.

## Structure du code

Tout le projet tient dans `ocsh.c`, organisé en sections :

| Section | Contenu |
|---|---|
| État global | `$?`, `$!`, mode interactif, couleurs |
| Variables, alias, jobs, historique | tables et fonctions associées |
| Builtins | `go`, `quit`, `path`, `say`, `info`, `past`, `osinfo`, `export`, `unset`, `alias`, `jobs`, `source` |
| Expansion | `$VAR`, `${VAR}`, `$?`, `$!`, `$$`, `$(...)` et backticks |
| Tokenizer | découpe la ligne en mots et opérateurs (`->`, `>`, `>>`, `<`, `&`) |
| Exécution | vérification des noms, alias, redirections (`dup2`), pipeline (`fork` + `pipe` + `execvp`) |
| Mode script | `if` / `for` / `while` |
| Éditeur de ligne | `termios`, historique, complétion, prompt |
| `main` | signaux, boucle REPL |

## Concepts à couvrir à l'oral

- **Programme vs processus** : un programme est un fichier sur disque, un processus est
  son exécution (PID, espace mémoire, descripteurs de fichiers).
- **fork / exec / wait** : `fork` duplique le processus, `exec` remplace l'image
  mémoire du fils par un autre programme (le PID reste le même), `wait` récupère le
  statut du fils.
- **Zombie / orphelin** : un zombie est un fils terminé que le père n'a pas encore
  attendu ; un orphelin est un fils dont le père est mort (adopté par `init`).
  `SIGCHLD` + `waitpid(WNOHANG)` évitent les zombies.
- **Pourquoi `go` (`cd`) est un builtin** : `chdir` modifie le répertoire du processus
  qui l'appelle. Dans un fils forké, le changement mourrait avec lui. Même raison pour
  `quit`, `export` et `unset`.
- **Pipe comme IPC** : `pipe()` crée un tampon noyau avec deux descripteurs (lecture et
  écriture) ; `dup2` les branche sur stdin / stdout des deux fils.
- **Signaux** : `SIGINT` (Ctrl-C) est capturé par le shell, remis par défaut dans les
  fils ; `SIGCHLD` prévient le père qu'un fils a changé d'état.
- **Frontière appels système (user / kernel)** : `fork`, `execve`, `read`, `write`,
  `pipe`, `dup2`... sont des entrées dans le noyau (instruction `syscall`) ; tout le
  reste (parsing, expansion, historique, couleurs) est du code utilisateur.

## Limites connues

- Les noms bash (`ls`, `cat`, `cd`, `echo`...) et `|` sont refusés ; l'aide se demande
  avec `--info` (pas `--help`).
- Pas de `&&`, `||`, `;` ni de globbing (`*`) : il faudrait un `glob()` à ajouter.
- Un résultat de `$(...)` contenant des guillemets ou des opérateurs est re-découpé.
- `fg` / `bg` (job control complet avec groupes de processus) ne sont pas implémentés.
- Les couleurs supposent un terminal compatible ANSI (la plupart le sont).
