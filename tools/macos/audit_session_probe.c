/* SPDX-License-Identifier: MIT */
#include <bsm/audit_session.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static int check_session_events(void) {
    int error = 1;
    au_sdev_handle_t *local = au_sdev_open(AU_SDEVF_NONBLOCK);
    au_sdev_handle_t *all = au_sdev_open(AU_SDEVF_ALLSESSIONS | AU_SDEVF_NONBLOCK);
    if (!local || !all) {
        printf("audit probe open failed %d\n", errno);
        goto done;
    }
    struct pollfd stream = {au_sdev_fd(all), POLLIN, 0};
    struct pollfd own = {au_sdev_fd(local), POLLIN, 0};
    pid_t child = fork();
    if (child == 0) {
        auditinfo_addr_t a = {.ai_auid = AU_DEFAUDITID, .ai_asid = AU_ASSIGN_ASID};
        a.ai_termid.at_type = AU_IPv4;
        if (setaudit_addr(&a, sizeof(a))) _exit(21);
        if (getaudit_addr(&a, sizeof(a))) _exit(22);
        a.ai_termid.at_port = 42;
        if (setaudit_addr(&a, sizeof(a))) _exit(23);
        _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || status) {
        printf("audit probe child failed %d\n", status);
        goto done;
    }
    int expected[] = {AUE_SESSION_START, AUE_SESSION_UPDATE, AUE_SESSION_END};
    au_asid_t session = 0;
    for (int i = 0; i < 3; ++i) {
        int event = 0;
        auditinfo_addr_t a = {0};
        if (i == 0 && poll(&stream, 1, 2000) != 1) {
            printf("audit probe poll failed %d\n", errno);
            goto done;
        }
        int rc = au_sdev_read_aia(all, &event, &a);
        printf("audit probe read %d rc %d errno %d event %d session %u port %d\n",
               i, rc, rc ? errno : 0, event, a.ai_asid, a.ai_termid.at_port);
        if (!i) session = a.ai_asid;
        if (rc || event != expected[i] || !session || session != a.ai_asid ||
            (i && a.ai_termid.at_port != 42)) goto done;
    }
    if (poll(&own, 1, 50) != 0) goto done;
    error = 0;
done:
    if (local) au_sdev_close(local);
    if (all) au_sdev_close(all);
    printf("audit probe result %d\n", error);
    return error;
}

#ifndef MINE_AUDIT_EMBEDDED
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    return check_session_events();
}
#endif
