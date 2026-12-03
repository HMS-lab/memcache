# Frequent Master Switches in HA Mode

## Symptoms

In HA mode, the master repeatedly switches between master and backup roles. The master initialization logs include:

```output
2026-06-02 08:57:07.344376 20 warning [MMC_leader_election.cpp:26 Logger] Updated label of self.pod_name=grtest-mmc-1-mmc-meta-0 to labels={'role': 'master'}
2026-06-02 08:57:07.344405 20 debug [MMC_leader_election.cpp:105 ElectionLoop] Election loop circle, pod-grtest-mmc-1-mmc-meta-0, times=33
2026-06-02 08:57:08.832026 24 warning [MMC_leader_election.cpp:189 RenewLease] Renew loop acquired Python GIL, pod-grtest-mmc-1-mmc-meta-0
2026-06-02 08:57:08.848462 24 debug [MMC_leader_election.cpp:206 RenewLease] Succeed in updating lease-grtest-mmc-1-mmc-meta-Lease: curHolder=grtest-mmc-1-mmc-meta-0, leaseDuration=30, renewTime=2026-06-02 08:57:38.848462, current=2026-06-02 08:57:38.848462, retry period=30
2026-06-02 08:57:10.344572 20 debug [MMC_leader_election.cpp:105 ElectionLoop] Election loop circle, pod-grtest-mmc-1-mmc-meta-0, times=64
2026-06-02 08:57:10.344681 20 debug [MMC_leader_election.cpp:107 ElectionLoop] Election loop acquired Python GIL, pod-grtest-mmc-1-mmc-meta-0
2026-06-02 08:57:10.344710 20 debug [MMC_leader_election.cpp:147 CheckLeaderStatus] Pod grtest-mmc-1-mmc-meta-0 labels={'role': 'master'}
2026-06-02 08:57:10.360390 20 warning [MMC_leader_election.cpp:26 Logger] Updated label of self.pod_name=grtest-mmc-1-mmc-meta-0 to labels={'role': 'backup'}
```

## Root Causes

Common causes include:

### 1. 🔥 Renewal failure → demotion → detection of self as holder → promotion → repeat

- RenewLoop Every 3s renewal, is Leader_=false, label changes backup as soon as the network shakes/APIServer slow/409 conflict leads to the failure of renewal.
- The same process ElectionLoop is also checked for each 3s case, finding that holder is still himself, and immediately retakes it, label becomes master.
- 3s inside label just jumps back and forth.

**Solution**

Check cluster networking or increase `leaseDurationSeconds` from 10 to 20–30.

### 2. 🔥 Node clocks are not synchronized

- check_leader_status uses local time to determine whether the lease has expired.
- If A is two seconds ahead of B, B can conclude that the lease has expired and try to take over as leader.
- A considers that the conflict between the two sides is still valid.
- The deployment document requires manual set-time, and the production environment is largely biased.

**Solution**

Manually synchronizing Pod's clock.

### 3. External controller automatically cleans up K8s lease information

The vast majority of problem scenes are in the 1 and 2 scenario, and if not, it is highly likely that the user code will regularly clean up K8s lease information.

**Solution**

It needs to be sorted out by the users themselves.
