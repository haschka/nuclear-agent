/* skills.h - skills: instructions for particular kinds of tasks, loaded on demand
 *
 * A skill is a directory with a SKILL.md: a front matter with name and
 * description, then the instructions; other files in the directory
 * (scripts, references) belong to it. The system prompt lists the names and
 * descriptions only; the skill tool returns the instructions when a task
 * needs them, and /<name> in the composer runs one directly. */
#ifndef NA_SKILLS_H
#define NA_SKILLS_H

typedef struct {
    char *name;
    char *description;
    char *dir;  /* the skill's directory */
    char *path; /* its SKILL.md */
} skill_t;

/* scan the skill directories (the user's, the project's in cwd, and
 * CF.skills.paths); then register the skill tool if there are any */
void skills_init(const char *cwd);
int skills_count(void);
const skill_t *skill_at(int i);
const skill_t *skill_find(const char *name);
/* the instructions of a skill: SKILL.md after the front matter (malloc'd), NULL if unreadable */
char *skill_body(const skill_t *s);
/* the system prompt section listing the skills, or NULL (malloc'd) */
char *skills_prompt(void);

#endif
