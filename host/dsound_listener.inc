// OD-16c79a3b-79a21b: FMOD passes a DS3DLISTENER on the guest stack with DS3D_DEFERRED.
// Copy before returning. Only CommitDeferredSettings publishes it to the mixer.
typedef struct {
    uint32_t size;
    float position[3], velocity[3], front[3], top[3];
    float distance, rolloff, doppler;
} ListenerParams;
_Static_assert(sizeof(ListenerParams) == 64, "DS3DLISTENER ABI");
static ListenerParams pending_listener;

static void apply_listener(const ListenerParams *p) {
    memcpy(lis_pos, p->position, sizeof lis_pos);
    memcpy(lis_front, p->front, sizeof lis_front);
    memcpy(lis_top, p->top, sizeof lis_top);
    lis_rolloff = p->rolloff;
}

static uint32_t IDirectSound3DListener_SetAllParameters(Ctx *c) {
    SELF(I_L3D);
    uint32_t addr = ARG(1), deferred = ARG(2);
    ListenerParams p;
    if (!addr || deferred > 1 || ld(c, addr, 4) != sizeof p) return DSERR_INVALIDPARAM;
    for (unsigned i = 0; i < sizeof p; i += 4) {
        uint32_t word = ld(c, addr + i, 4);
        memcpy((char *)&p + i, &word, 4);
    }
    if (!(p.distance > 0 && p.rolloff >= 0 && p.rolloff <= 10 &&
          p.doppler >= 0 && p.doppler <= 10)) return DSERR_INVALIDPARAM;
    pthread_mutex_lock(&mx);
    if (deferred) pending_listener = p;
    else {
        pending_listener.size = 0;
        apply_listener(&p);
    }
    pthread_mutex_unlock(&mx);
    return DS_OK;
}

static void commit_listener(void) {
    pthread_mutex_lock(&mx);
    if (pending_listener.size) {
        apply_listener(&pending_listener);
        pending_listener.size = 0;
    }
    pthread_mutex_unlock(&mx);
}
