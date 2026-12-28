/*
 * test_unplug.c - a sound card that is unplugged on Linux
 *
 * miniaudio must stop waiting for a card that is gone. No sound device is used:
 * poll() reports a closed file the way the kernel reports an unplugged card.
 *
 * Part of tcid, a TCI server for radios supported by Hamlib.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "../third_party/miniaudio/miniaudio.c"

#include <unistd.h>

#include "check.h"

static int state;

static int fake_revents(ma_snd_pcm_t *pcm, struct pollfd *fds, unsigned int n,
                        unsigned short *revents)
{
    (void) pcm;
    (void) n;
    *revents = (unsigned short) fds[0].revents;
    return 0;
}

static ma_snd_pcm_state_t fake_state(ma_snd_pcm_t *pcm)
{
    (void) pcm;
    return state;
}

static ma_result wait_for(int fd, short event)
{
    static ma_context context;
    static ma_device device;
    struct pollfd fds[2] = { { -1, POLLIN, 0 }, { fd, event, 0 } };

    context.alsa.snd_pcm_poll_descriptors_revents = (ma_proc) fake_revents;
    context.alsa.snd_pcm_state = (ma_proc) fake_state;
    device.pContext = &context;
    return ma_device_wait__alsa(&device, NULL, fds, 2, event);
}

int main(void)
{
    int ends[2];

    alarm(10);      /* the fault is a wait without end */
    CHECK(pipe(ends) == 0);

    /* A card that works */
    state = MA_SND_PCM_STATE_RUNNING;
    CHECK(write(ends[1], "x", 1) == 1);
    CHECK(wait_for(ends[0], POLLIN) == MA_SUCCESS);
    CHECK(wait_for(ends[1], POLLOUT) == MA_SUCCESS);

    /* POLLERR, and the state says why: no one reads this pipe any more */
    close(ends[0]);
    state = MA_SND_PCM_STATE_DISCONNECTED;
    CHECK(wait_for(ends[1], POLLIN) == MA_NO_DEVICE);

    /* POLLNVAL, and the state is out of date */
    close(ends[1]);
    state = MA_SND_PCM_STATE_RUNNING;
    CHECK(wait_for(ends[1], POLLIN) == MA_NO_DEVICE);
    CHECK(wait_for(ends[1], POLLOUT) == MA_NO_DEVICE);
    return DONE();
}
