# OCSH — Mini Shell

## 1. Présentation du projet

OCSH est un mini-shell développé en langage C dans le cadre du cours de Systèmes d'exploitation.

Il permet à l'utilisateur d'interagir avec le système à travers une interface en ligne de commande.

Le programme affiche une invite de commande `ocsh>` et permet de saisir des commandes.

## 2. Fonctionnalités

Le mini-shell propose notamment :

- Une invite de commande personnalisée.
- L'exécution de commandes.
- La gestion des commandes internes et externes.
- La gestion de scripts simples.
- La prise en charge de structures conditionnelles et de boucles sur une seule ligne :
  - if
  - for
  - while

Remarque : les blocs de scripts multilignes ne sont pas pris en charge.

## 3. Prérequis

Pour compiler et exécuter le projet, il faut disposer de :

- Un système Linux ou WSL Ubuntu.
- GCC (compilateur C).
- Un terminal.

## 4. Installation et compilation

Ouvrir un terminal dans le dossier `code` contenant le fichier `ocsh.c`.

Exécuter la commande suivante :

```bash
gcc -Wall -Wextra -o ocsh ocsh.c
```

Cette commande permet de compiler le programme et de générer l'exécutable `ocsh`.

## 5. Exécution

Pour lancer le mini-shell, utiliser :

```bash
./ocsh
```

Une fois lancé, le terminal affiche :

```text
ocsh>
```

L'utilisateur peut alors saisir ses commandes.

## 6. Organisation des fichiers

```text
code/
├── ocsh.c
├── ocsh
└── README.md
```

- `ocsh.c` : code source du mini-shell.
- `ocsh` : fichier exécutable généré après compilation.
- `README.md` : documentation du projet.

## 7. Auteurs

Projet réalisé par les étudiants suivants :

1. Otmane Tantan
2. Aymane Jouiet
3. Taha Amine Missaoui Hajib
4. Rayan Bousallah

## 8. Enseignant

Pr. Ilias Tougui

## 9. Cadre du projet

Projet réalisé dans le cadre du cours de Systèmes d'exploitation.