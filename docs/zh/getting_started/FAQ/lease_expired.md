# Lease Expiration During Inference

## Symptoms

The reasoned framework service failed to take KVCache in the reasoning process, reporting errors similar to those set out below.

```output
batch get lease expired.
batch copy read lease expired
lease expired after read.
```

## Root Cause

The reason for this problem is that when reading data, you start reading metadata at Meta, which records the actual time of the moment and the time of a lease (default 10s), which means that if subsequent reading data exceeds the time of the lease, the lease above will expire. This problem may be triggered if the data of single-batch copy are too large.

## Solution

Increase the MetaService setting `ock.mmc.meta.lease_ttl_ms`, for example to `50000`.
