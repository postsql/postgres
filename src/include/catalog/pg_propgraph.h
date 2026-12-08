/*-------------------------------------------------------------------------
 *
 * pg_propgraph.h
 *	  definition of the "property graph" system catalog (pg_propgraph)
 *
 * Stores each property graph's analyzed definition as a serialized
 * PropertyGraphDef parse tree (pg_node_tree), analogous to how pg_rewrite
 * stores analyzed VIEW definitions.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/catalog/pg_propgraph.h
 *
 * NOTES
 *	  The Catalog.pm module reads this file and derives schema
 *	  information.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PG_PROPGRAPH_H
#define PG_PROPGRAPH_H

#include "catalog/genbki.h"
#include "catalog/pg_propgraph_d.h"

/* ----------------
 *		pg_propgraph definition.  cpp turns this into
 *		typedef struct FormData_pg_propgraph
 * ----------------
 */
BEGIN_CATALOG_STRUCT

CATALOG(pg_propgraph,6466,PropgraphRelationId)
{
	Oid			oid;

	/* OID of the property graph relation in pg_class */
	Oid			pgrelid BKI_LOOKUP(pg_class);

#ifdef CATALOG_VARLEN			/* variable-length fields start here */
	/* Serialized PropertyGraphDef parse tree */
	pg_node_tree pgdef BKI_FORCE_NOT_NULL;
#endif
} FormData_pg_propgraph;

END_CATALOG_STRUCT

/* ----------------
 *		Form_pg_propgraph corresponds to a pointer to a tuple with
 *		the format of pg_propgraph relation.
 * ----------------
 */
typedef FormData_pg_propgraph *Form_pg_propgraph;

DECLARE_TOAST(pg_propgraph, 6479, 6480);

DECLARE_UNIQUE_INDEX_PKEY(pg_propgraph_oid_index, 6467, PropgraphOidIndexId, pg_propgraph, btree(oid oid_ops));
DECLARE_UNIQUE_INDEX(pg_propgraph_relid_index, 6468, PropgraphRelidIndexId, pg_propgraph, btree(pgrelid oid_ops));

MAKE_SYSCACHE(PROPGRAPHOID, pg_propgraph_oid_index, 128);
MAKE_SYSCACHE(PROPGRAPHRELID, pg_propgraph_relid_index, 128);

#ifdef EXPOSE_TO_CLIENT_CODE

#define PGEKIND_VERTEX			'v'
#define PGEKIND_EDGE			'e'

#endif							/* EXPOSE_TO_CLIENT_CODE */

#endif							/* PG_PROPGRAPH_H */
