# Enrollment trust for republished external resources

The `--mesh-join` enrollment prompt now asks:

> Trust this enrolled server's republished external resources
> (map layers, propagation data, catalogs)? [Y/n]:

The default answer is **Yes**. This applies to the authenticated issuer of
the enrollment invitation, not every discovered peer in the mesh.

The choice is stored in `mesh_resource_source_trust(domain,node_uuid,
accept_resources,changed_at)` in the local master database **only after**
the issuer's pinned identity and enrollment acknowledgement are verified.
A No answer persists `accept_resources=0` without undoing mesh enrollment.
Unattended token-file enrollment without an accessible TTY uses the documented
Yes default and reports that choice.

Older explicitly enrolled peers without a resource-specific preference **remain trusted**. A missing preference row defaults to Yes only where the issuer already exists in `mesh_explicit_trust`; an explicit No overrides that default. TOFU/transit-only peers are not granted resource trust. Future snapshot consumers must call the
`rr_resource_source_trusted()` policy check against both this table and
`mesh_explicit_trust` after verifying the signed sending identity.

The local `resources.authoritative` option is separate: it controls whether
this server opts in to *publishing* its own snapshots. Neither flag elevates
rig control, configuration rights or arbitrary network access.

The snapshot receiver, source-signature verification and cross-cluster routing
are still to be connected to this gate. Storing this preference alone does not
mean the network accepts peer snapshots yet.
