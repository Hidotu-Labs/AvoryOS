/* Weighted-fairness ratio check (host simulation on the real pulse.c):
 * two entities at weight ratios 1:1, 2:1, 4:1, 10:1, 100:1, 20k slices of
 * 250us each; reports achieved exec-time ratio vs ideal.  Backend selected
 * at compile time (-DPULSE_RQ_BACKEND_{RBTREE,VANE,BUCKET}=1). */
#include <ascension/sched/pulse.h>
#include <stdio.h>
#include <stdlib.h>
uint64_t host_mock_now_ns = 1000000ULL;
uint64_t lapic_timer_get_ns(void){return host_mock_now_ns;}
int main(void){
    const uint32_t ratios[]={1,2,4,10,100};
#ifdef PULSE_RQ_BACKEND_VANE
    const char *bn="vane";
#elif defined(PULSE_RQ_BACKEND_BUCKET)
    const char *bn="bucket";
#else
    const char *bn="rbtree";
#endif
    for (unsigned ri=0; ri<sizeof(ratios)/sizeof(ratios[0]); ri++){
        uint32_t ratio=ratios[ri];
        struct pulse_rq rq; pulse_rq_init(&rq);
        struct pulse_entity e[2];
        for(int i=0;i<2;i++){pulse_entity_init(&e[i],0,0); pulse_place_new(&rq,&e[i]); pulse_enqueue_entity(&rq,&e[i]);}
        pulse_set_weight(&e[0],1024*ratio);
        pulse_set_weight(&e[1],1024);
        uint64_t now=1000000ULL;
        /* ensure running entity picks by service (both at floor) */
        for(uint64_t t=0;t<20000;t++){
            if(!rq.curr){
                struct pulse_entity *p=pulse_pick_next_entity(&rq);
                if(p) pulse_set_next_entity(&rq,p,now);
            }
            now+=250000ULL; /* 250us slices */
            if(rq.curr){
                pulse_update_curr(&rq,now);
                struct pulse_entity *pr=rq.curr;
                pulse_put_prev_entity(&rq,pr);
                pulse_prepare_requeue(&rq,pr,false);
                pulse_enqueue_entity(&rq,pr);
            }
            if(!pulse_validate_rq(&rq)){printf("INVALID ratio=%u t=%llu\n",ratio,(unsigned long long)t); return 1;}
        }
        uint64_t a=e[0].prev_sum_exec_ns, b=e[1].prev_sum_exec_ns;
        double got = b? (double)a/(double)b : 0;
        double err = (got-ratio)/(double)ratio*100.0;
        printf("{\"backend\":\"%s\",\"ratio\":%u,\"got\":%.4f,\"err_pct\":%.3f,\"a_ms\":%llu,\"b_ms\":%llu}\n",
               bn,ratio,got,err,(unsigned long long)(a/1000000),(unsigned long long)(b/1000000));
    }
    return 0;
}
