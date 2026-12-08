/*-------------------------------------------------------------------------
 *
 * propgraphcmds.c
 *	  property graph creation, alteration, and parse-tree catalog support
 *
 * Property graph definitions are stored as serialized PropertyGraphDef
 * parse trees in pg_propgraph.pgdef (analogous to pg_rewrite for VIEWs).
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/commands/propgraphcmds.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_am.h"
#include "catalog/pg_attribute.h"
#include "catalog/pg_class.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_depend.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_propgraph.h"
#include "catalog/pg_rewrite.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "commands/propgraphcmds.h"
#include "commands/tablecmds.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/parse_clause.h"
#include "parser/parse_coerce.h"
#include "parser/parse_collate.h"
#include "parser/parse_relation.h"
#include "parser/parse_target.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/ruleutils.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"


static List *propgraph_element_get_key(ParseState *pstate,
									   const List *key_clause,
									   Relation element_rel,
									   const char *aliasname,
									   int location);
static void propgraph_edge_get_ref_keys(ParseState *pstate,
										const List *keycols,
										const List *refcols,
										Relation edge_rel,
										Relation ref_rel,
										const char *aliasname,
										int location,
										const char *type,
										List **outkey,
										List **outref,
										List **outeqop);
static List *attnum_list_from_columns(ParseState *pstate,
									  const List *colnames,
									  int location,
									  Relation element_rel);
static List *build_element_properties(Oid relid,
									  const PropGraphProperties *properties);
static List *build_element_labels(Oid relid,
								  const char *aliasname,
								  const List *raw_labels);
static void validate_propgraph_def(PropertyGraphDef *pgdef);
static void check_propgraph_select_privs(const PropertyGraphDef *pgdef,
										 Oid userid);
static Oid	store_propgraph_def(Oid pgrelid, PropertyGraphDef *pgdef,
								bool is_update);
static void record_propgraph_dependencies(Oid pgdefOid, Oid pgrelid,
										  const PropertyGraphDef *pgdef);


/* ================================================================
 * Lookup & inspection helpers over PropertyGraphDef
 * ================================================================
 */

/*
 * Load and deserialize the PropertyGraphDef parse tree for a property graph,
 * caching the parsed tree in the relation's relcache entry (rd_propgraph,
 * analogous to rd_rules for views) so repeated GRAPH_TABLE parse/rewrite calls
 * avoid re-deserializing pg_propgraph.pgdef.
 *
 * Callers must treat the returned tree as read-only (copyObject() before
 * mutating, as AlterPropGraph() does).
 */
PropertyGraphDef *
get_propgraph_def(Oid propgraphid)
{
	Relation	pgrel;
	PropertyGraphDef *pgdef;

	pgrel = relation_open(propgraphid, AccessShareLock);
	if (pgrel->rd_propgraph == NULL)
	{
		HeapTuple	tup;
		Datum		datum;
		char	   *defstr;
		MemoryContext pgcxt;
		MemoryContext oldcxt;

		tup = SearchSysCache1(PROPGRAPHRELID, ObjectIdGetDatum(propgraphid));
		if (!HeapTupleIsValid(tup))
			elog(ERROR, "cache lookup failed for property graph %u", propgraphid);

		datum = SysCacheGetAttrNotNull(PROPGRAPHRELID, tup, Anum_pg_propgraph_pgdef);
		defstr = TextDatumGetCString(datum);
		ReleaseSysCache(tup);

		pgcxt = AllocSetContextCreate(CurrentMemoryContext,
									  "property graph cache",
									  ALLOCSET_SMALL_SIZES);
		MemoryContextSetIdentifier(pgcxt, RelationGetRelationName(pgrel));
		oldcxt = MemoryContextSwitchTo(pgcxt);
		pgdef = castNode(PropertyGraphDef, stringToNode(defstr));
		MemoryContextSwitchTo(oldcxt);
		pfree(defstr);

		MemoryContextSetParent(pgcxt, CacheMemoryContext);
		pgrel->rd_propgraph = pgdef;
		pgrel->rd_propgraphcxt = pgcxt;
	}

	pgdef = pgrel->rd_propgraph;
	relation_close(pgrel, NoLock);

	return pgdef;
}

PropertyGraphElementDef *
propgraph_find_element(const PropertyGraphDef *pgdef, const char *alias)
{
	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		if (strcmp(elem->alias, alias) == 0)
			return elem;
	}
	return NULL;
}

PropertyGraphPropInfo *
propgraph_find_property(const PropertyGraphDef *pgdef, const char *propname)
{
	foreach_node(PropertyGraphPropInfo, prop, pgdef->properties)
	{
		if (strcmp(prop->propname, propname) == 0)
			return prop;
	}
	return NULL;
}

bool
propgraph_has_label(const PropertyGraphDef *pgdef, const char *labelname)
{
	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		if (propgraph_elem_find_label(elem, labelname) != NULL)
			return true;
	}
	return false;
}

PropertyGraphLabelDef *
propgraph_elem_find_label(const PropertyGraphElementDef *elem,
						  const char *labelname)
{
	foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
	{
		if (strcmp(lbl->labelname, labelname) == 0)
			return lbl;
	}
	return NULL;
}

PropertyGraphPropertyDef *
propgraph_label_find_property(const PropertyGraphLabelDef *lbl,
							  const char *propname)
{
	foreach_node(PropertyGraphPropertyDef, prop, lbl->properties)
	{
		if (strcmp(prop->propname, propname) == 0)
			return prop;
	}
	return NULL;
}

bool
propgraph_label_has_property(const PropertyGraphDef *pgdef,
							 const char *labelname,
							 const char *propname)
{
	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		PropertyGraphLabelDef *lbl = propgraph_elem_find_label(elem, labelname);

		if (lbl != NULL)
			return (propgraph_label_find_property(lbl, propname) != NULL);
	}
	return false;
}

Node *
propgraph_elem_find_property_expr(const PropertyGraphElementDef *elem,
								  const char *propname)
{
	foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
	{
		PropertyGraphPropertyDef *prop = propgraph_label_find_property(lbl, propname);

		if (prop != NULL)
			return prop->expr;
	}
	return NULL;
}

/* ================================================================
 * Element construction helpers
 * ================================================================
 */

static PropertyGraphElementDef *
build_vertex_element_def(ParseState *pstate,
						 const PropGraphVertex *vertex,
						 char *components_persistence)
{
	PropertyGraphElementDef *elem = makeNode(PropertyGraphElementDef);
	Relation	rel;

	elem->kind = PGEKIND_VERTEX;
	elem->relid = RangeVarGetRelid(vertex->vtable, AccessShareLock, false);
	rel = table_open(elem->relid, NoLock);

	if (components_persistence && rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP)
		*components_persistence = RELPERSISTENCE_TEMP;

	elem->alias = pstrdup(vertex->vtable->alias
						  ? vertex->vtable->alias->aliasname
						  : vertex->vtable->relname);
	elem->key_attnums = propgraph_element_get_key(pstate, vertex->vkey, rel,
												  elem->alias, vertex->location);
	elem->labels = build_element_labels(elem->relid, elem->alias, vertex->labels);

	table_close(rel, NoLock);
	return elem;
}

static PropertyGraphElementDef *
build_edge_element_def(ParseState *pstate,
					   const PropGraphEdge *edge,
					   const PropertyGraphDef *pgdef,
					   char *components_persistence)
{
	PropertyGraphElementDef *elem = makeNode(PropertyGraphElementDef);
	PropertyGraphElementDef *src_elem;
	PropertyGraphElementDef *dest_elem;
	Relation	rel;
	Relation	srcrel;
	Relation	destrel;

	elem->kind = PGEKIND_EDGE;
	elem->relid = RangeVarGetRelid(edge->etable, AccessShareLock, false);
	rel = table_open(elem->relid, NoLock);

	if (components_persistence && rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP)
		*components_persistence = RELPERSISTENCE_TEMP;

	elem->alias = pstrdup(edge->etable->alias
						  ? edge->etable->alias->aliasname
						  : edge->etable->relname);
	elem->key_attnums = propgraph_element_get_key(pstate, edge->ekey, rel,
												  elem->alias, edge->location);

	src_elem = propgraph_find_element(pgdef, edge->esrcvertex);
	if (!src_elem || src_elem->kind != PGEKIND_VERTEX)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("source vertex \"%s\" of edge \"%s\" does not exist",
						edge->esrcvertex, elem->alias),
				 parser_errposition(pstate, edge->location)));

	dest_elem = propgraph_find_element(pgdef, edge->edestvertex);
	if (!dest_elem || dest_elem->kind != PGEKIND_VERTEX)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
				 errmsg("destination vertex \"%s\" of edge \"%s\" does not exist",
						edge->edestvertex, elem->alias),
				 parser_errposition(pstate, edge->location)));

	elem->src_vertex = pstrdup(src_elem->alias);
	elem->dest_vertex = pstrdup(dest_elem->alias);

	srcrel = table_open(src_elem->relid, AccessShareLock);
	destrel = table_open(dest_elem->relid, AccessShareLock);

	propgraph_edge_get_ref_keys(pstate, edge->esrckey, edge->esrcvertexcols,
								rel, srcrel, elem->alias, edge->location, "SOURCE",
								&elem->src_key_attnums, &elem->src_ref_attnums,
								&elem->src_eqops);
	propgraph_edge_get_ref_keys(pstate, edge->edestkey, edge->edestvertexcols,
								rel, destrel, elem->alias, edge->location, "DESTINATION",
								&elem->dest_key_attnums, &elem->dest_ref_attnums,
								&elem->dest_eqops);

	table_close(destrel, NoLock);
	table_close(srcrel, NoLock);

	elem->labels = build_element_labels(elem->relid, elem->alias, edge->labels);

	table_close(rel, NoLock);
	return elem;
}

/* ================================================================
 * CREATE PROPERTY GRAPH
 * ================================================================
 */

ObjectAddress
CreatePropGraph(ParseState *pstate, const CreatePropGraphStmt *stmt)
{
	CreateStmt *cstmt = makeNode(CreateStmt);
	PropertyGraphDef *pgdef = makeNode(PropertyGraphDef);
	char		components_persistence = RELPERSISTENCE_PERMANENT;
	ObjectAddress pgaddress;
	Oid			pgdefOid;

	if (stmt->pgname->relpersistence == RELPERSISTENCE_UNLOGGED)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("property graphs cannot be unlogged because they do not have storage")));

	foreach_node(PropGraphVertex, vertex, stmt->vertex_tables)
	{
		PropertyGraphElementDef *velem;

		velem = build_vertex_element_def(pstate, vertex, &components_persistence);
		if (propgraph_find_element(pgdef, velem->alias) != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_TABLE),
					 errmsg("alias \"%s\" used more than once as element table",
							velem->alias),
					 parser_errposition(pstate, vertex->location)));

		pgdef->elements = lappend(pgdef->elements, velem);
	}

	foreach_node(PropGraphEdge, edge, stmt->edge_tables)
	{
		PropertyGraphElementDef *eelem;

		eelem = build_edge_element_def(pstate, edge, pgdef, &components_persistence);
		if (propgraph_find_element(pgdef, eelem->alias) != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_TABLE),
					 errmsg("alias \"%s\" used more than once as element table",
							eelem->alias),
					 parser_errposition(pstate, edge->location)));

		pgdef->elements = lappend(pgdef->elements, eelem);
	}

	/* Validate graph-wide consistency and populate pgdef->properties */
	validate_propgraph_def(pgdef);

	/*
	 * Verify SELECT privilege on all referenced element tables/columns
	 * (ISO/IEC 9075-16 Clause 11.19 Access Rule 2).
	 */
	check_propgraph_select_privs(pgdef, GetUserId());

	cstmt->relation = stmt->pgname;
	cstmt->options = stmt->options;
	cstmt->oncommit = ONCOMMIT_NOOP;

	/*
	 * Automatically make it temporary if any component tables are temporary
	 * (see also DefineView()).
	 */
	if (stmt->pgname->relpersistence == RELPERSISTENCE_PERMANENT &&
		components_persistence == RELPERSISTENCE_TEMP)
	{
		cstmt->relation = copyObject(cstmt->relation);
		cstmt->relation->relpersistence = RELPERSISTENCE_TEMP;
		ereport(NOTICE,
				(errmsg("property graph \"%s\" will be temporary",
						stmt->pgname->relname)));
	}

	pgaddress = DefineRelation(cstmt, RELKIND_PROPGRAPH, InvalidOid, NULL, NULL);

	pgdefOid = store_propgraph_def(pgaddress.objectId, pgdef, false);
	record_propgraph_dependencies(pgdefOid, pgaddress.objectId, pgdef);

	CommandCounterIncrement();

	return pgaddress;
}

/* ================================================================
 * Key, label, and property expression analysis
 * ================================================================
 */

static List *
propgraph_element_get_key(ParseState *pstate, const List *key_clause,
						  Relation element_rel, const char *aliasname, int location)
{
	List	   *attnums = NIL;

	if (key_clause == NIL)
	{
		Oid			pkidx = RelationGetPrimaryKeyIndex(element_rel, false);

		if (!pkidx)
			ereport(ERROR,
					errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					errmsg("no key specified and no suitable primary key exists for definition of element \"%s\"",
						   aliasname),
					parser_errposition(pstate, location));
		else
		{
			Relation	indexDesc = index_open(pkidx, AccessShareLock);
			int			nkeys = IndexRelationGetNumberOfKeyAttributes(indexDesc);

			for (int i = 0; i < nkeys; i++)
				attnums = lappend_int(attnums, indexDesc->rd_index->indkey.values[i]);
			index_close(indexDesc, NoLock);
		}
	}
	else
		attnums = attnum_list_from_columns(pstate, key_clause, location, element_rel);

	return attnums;
}

static void
propgraph_edge_get_ref_keys(ParseState *pstate,
							const List *keycols, const List *refcols,
							Relation edge_rel, Relation ref_rel,
							const char *aliasname, int location, const char *type,
							List **outkey, List **outref, List **outeqop)
{
	List	   *keyattnums = NIL;
	List	   *refattnums = NIL;
	List	   *keyeqops = NIL;

	Assert((keycols && refcols) || (!keycols && !refcols));

	if (keycols)
	{
		ListCell   *lc1,
				   *lc2;

		if (list_length(keycols) != list_length(refcols))
			ereport(ERROR,
					errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					errmsg("mismatching number of columns in %s vertex definition of edge \"%s\"",
						   type, aliasname),
					parser_errposition(pstate, location));

		keyattnums = attnum_list_from_columns(pstate, keycols, location, edge_rel);
		refattnums = attnum_list_from_columns(pstate, refcols, location, ref_rel);

		forboth(lc1, keyattnums, lc2, refattnums)
		{
			AttrNumber	katt = lfirst_int(lc1);
			AttrNumber	ratt = lfirst_int(lc2);
			Oid			keytype,
						reftype;
			int32		keytypmod,
						reftypmod;
			Oid			keycoll,
						refcoll;
			Oid			opc,
						opf;
			Oid			eqop = InvalidOid;
			StrategyNumber strategy = BTEqualStrategyNumber;

			get_atttypetypmodcoll(RelationGetRelid(edge_rel), katt, &keytype, &keytypmod, &keycoll);
			get_atttypetypmodcoll(RelationGetRelid(ref_rel), ratt, &reftype, &reftypmod, &refcoll);

			opc = GetDefaultOpClass(reftype, BTREE_AM_OID);
			if (!OidIsValid(opc))
			{
				opc = GetDefaultOpClass(reftype, HASH_AM_OID);
				strategy = HTEqualStrategyNumber;
			}
			if (OidIsValid(opc))
			{
				opf = get_opclass_family(opc);
				if (OidIsValid(opf))
				{
					eqop = get_opfamily_member(opf, reftype, keytype, strategy);
					if (!OidIsValid(eqop) &&
						can_coerce_type(1, &keytype, &reftype, COERCION_IMPLICIT))
						eqop = get_opfamily_member(opf, reftype, reftype, strategy);
				}
			}

			if (!OidIsValid(eqop))
				ereport(ERROR,
						errcode(ERRCODE_SYNTAX_ERROR),
						errmsg("no equality operator exists for %s key comparison of edge \"%s\"",
							   type, aliasname),
						parser_errposition(pstate, location));

			if (keycoll != refcoll &&
				keycoll != DEFAULT_COLLATION_OID && refcoll != DEFAULT_COLLATION_OID &&
				OidIsValid(keycoll) && OidIsValid(refcoll))
				ereport(ERROR,
						errcode(ERRCODE_SYNTAX_ERROR),
						errmsg("collation mismatch in %s key of edge \"%s\": %s vs. %s",
							   type, aliasname,
							   get_collation_name(keycoll), get_collation_name(refcoll)),
						parser_errposition(pstate, location));

			keyeqops = lappend_oid(keyeqops, eqop);
		}
	}
	else
	{
		ForeignKeyCacheInfo *fk = NULL;

		foreach_node(ForeignKeyCacheInfo, tmp, RelationGetFKeyList(edge_rel))
		{
			if (tmp->confrelid == RelationGetRelid(ref_rel))
			{
				if (fk)
					ereport(ERROR,
							errcode(ERRCODE_SYNTAX_ERROR),
							errmsg("more than one suitable foreign key exists for %s key of edge \"%s\"",
								   type, aliasname),
							parser_errposition(pstate, location));
				fk = tmp;
			}
		}

		if (!fk)
			ereport(ERROR,
					errcode(ERRCODE_SYNTAX_ERROR),
					errmsg("no %s key specified and no suitable foreign key exists for definition of edge \"%s\"",
						   type, aliasname),
					parser_errposition(pstate, location));

		for (int i = 0; i < fk->nkeys; i++)
		{
			keyattnums = lappend_int(keyattnums, fk->conkey[i]);
			refattnums = lappend_int(refattnums, fk->confkey[i]);
			keyeqops = lappend_oid(keyeqops, fk->conpfeqop[i]);
		}
	}

	*outkey = keyattnums;
	*outref = refattnums;
	*outeqop = keyeqops;
}

static List *
attnum_list_from_columns(ParseState *pstate, const List *colnames,
						 int location, Relation element_rel)
{
	Oid			relid = RelationGetRelid(element_rel);
	List	   *attnums = NIL;

	foreach_node(String, col, colnames)
	{
		char	   *colname = strVal(col);
		AttrNumber	attnum = get_attnum(relid, colname);

		if (!attnum)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
					 errmsg("column \"%s\" of relation \"%s\" does not exist",
							colname, get_rel_name(relid)),
					 parser_errposition(pstate, location)));

		if (list_member_int(attnums, attnum))
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("graph key columns list must not contain duplicates"),
					 parser_errposition(pstate, location)));

		attnums = lappend_int(attnums, attnum);
	}

	return attnums;
}

static List *
build_element_properties(Oid relid, const PropGraphProperties *properties)
{
	List	   *proplist = NIL;
	List	   *result = NIL;
	ParseState *pstate;
	ParseNamespaceItem *nsitem;
	List	   *tp;
	Relation	rel;

	if (properties->all)
	{
		Relation	attRelation = table_open(AttributeRelationId, RowShareLock);
		ScanKeyData key[1];
		SysScanDesc scan;
		HeapTuple	attTup;

		ScanKeyInit(&key[0],
					Anum_pg_attribute_attrelid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(relid));
		scan = systable_beginscan(attRelation, AttributeRelidNumIndexId,
								  true, NULL, 1, key);
		while (HeapTupleIsValid(attTup = systable_getnext(scan)))
		{
			Form_pg_attribute att = (Form_pg_attribute) GETSTRUCT(attTup);
			ColumnRef  *cr;
			ResTarget  *rt;

			if (att->attnum <= 0 || att->attisdropped)
				continue;

			cr = makeNode(ColumnRef);
			cr->fields = list_make1(makeString(pstrdup(NameStr(att->attname))));
			cr->location = -1;

			rt = makeNode(ResTarget);
			rt->name = pstrdup(NameStr(att->attname));
			rt->val = (Node *) cr;
			rt->location = -1;

			proplist = lappend(proplist, rt);
		}
		systable_endscan(scan);
		table_close(attRelation, RowShareLock);
	}
	else
	{
		proplist = properties->properties;

		foreach_node(ResTarget, rt, proplist)
		{
			if (!rt->name && !IsA(rt->val, ColumnRef))
				ereport(ERROR,
						errcode(ERRCODE_SYNTAX_ERROR),
						errmsg("property name required"),
						parser_errposition(NULL, rt->location));
		}
	}

	rel = table_open(relid, AccessShareLock);
	pstate = make_parsestate(NULL);
	nsitem = addRangeTableEntryForRelation(pstate, rel, AccessShareLock,
										   NULL, false, true);
	addNSItemToQuery(pstate, nsitem, true, true, true);
	table_close(rel, NoLock);

	tp = transformTargetList(pstate, proplist, EXPR_KIND_PROPGRAPH_PROPERTY);
	if (pstate->p_resolve_unknowns)
		resolveTargetListUnknowns(pstate, tp);
	assign_expr_collations(pstate, (Node *) tp);

	foreach_node(TargetEntry, te, tp)
	{
		PropertyGraphPropertyDef *pdef;

		/* Reject duplicate property names within an explicit PROPERTIES clause */
		if (!properties->all)
		{
			foreach_node(PropertyGraphPropertyDef, existing, result)
			{
				if (strcmp(existing->propname, te->resname) == 0)
					ereport(ERROR,
							errcode(ERRCODE_DUPLICATE_OBJECT),
							errmsg("property \"%s\" specified more than once", te->resname));
			}
		}

		pdef = makeNode(PropertyGraphPropertyDef);
		pdef->propname = pstrdup(te->resname);
		pdef->expr = (Node *) te->expr;
		result = lappend(result, pdef);
	}

	free_parsestate(pstate);
	return result;
}

static List *
build_element_labels(Oid relid, const char *aliasname, const List *raw_labels)
{
	List	   *labels = NIL;

	foreach_node(PropGraphLabelAndProperties, lp, raw_labels)
	{
		const char *labelname = lp->label ? lp->label : aliasname;
		PropertyGraphLabelDef *ldef;

		foreach_node(PropertyGraphLabelDef, existing, labels)
		{
			if (strcmp(existing->labelname, labelname) == 0)
				ereport(ERROR,
						errcode(ERRCODE_DUPLICATE_OBJECT),
						errmsg("element \"%s\" already has label \"%s\"",
							   aliasname, labelname));
		}

		ldef = makeNode(PropertyGraphLabelDef);
		ldef->labelname = pstrdup(labelname);
		ldef->properties = build_element_properties(relid, lp->properties);
		labels = lappend(labels, ldef);
	}

	return labels;
}

/* ================================================================
 * Graph-wide SQL/PGQ consistency validation
 *
 * Enforces the three ISO/IEC 9075-16 tabular property graph descriptor
 * consistency rules and rebuilds pgdef->properties:
 *   1. Within a single element, properties of the same name across
 *      different labels must have identical expressions.
 *   2. Across the graph, all occurrences of the same label name must
 *      have the exact same set of property names.
 *   3. Across the graph, all properties of the same name must have
 *      identical data type, typmod, and collation.
 * ================================================================
 */
static void
validate_propgraph_def(PropertyGraphDef *pgdef)
{
	List	   *all_props = NIL;
	List	   *seen_labels = NIL;

	/* Rule 1 & Rule 3: per-element expression equality & graph-wide type consistency */
	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		List	   *elem_props = NIL;

		foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
		{
			foreach_node(PropertyGraphPropertyDef, prop, lbl->properties)
			{
				Oid			exprtypid = exprType(prop->expr);
				int32		exprtypmod = exprTypmod(prop->expr);
				Oid			exprcoll = exprCollation(prop->expr);
				AclResult	aclresult;
				PropertyGraphPropInfo *gprop = NULL;
				bool		seen_in_elem = false;

				/* Rule 1: same property name on same element => identical expr */
				foreach_node(PropertyGraphPropertyDef, ep, elem_props)
				{
					if (strcmp(ep->propname, prop->propname) == 0)
					{
						seen_in_elem = true;
						if (!equal(ep->expr, prop->expr))
						{
							List	   *dpctx = deparse_context_for(get_rel_name(elem->relid),
																	elem->relid);
							char	   *dpa = deparse_expression(ep->expr, dpctx, false, false);
							char	   *dpb = deparse_expression(prop->expr, dpctx, false, false);

							if (strcmp(dpa, dpb) > 0)
							{
								char	   *tmp = dpa;

								dpa = dpb;
								dpb = tmp;
							}
							ereport(ERROR,
									errcode(ERRCODE_SYNTAX_ERROR),
									errmsg("element \"%s\" property \"%s\" expression mismatch: %s vs. %s",
										   elem->alias, prop->propname, dpa, dpb),
									errdetail("In a property graph element, a property of the same name has to have the same expression in each label."));
						}
						break;
					}
				}
				if (!seen_in_elem)
					elem_props = lappend(elem_props, prop);

				/* Check type usage privileges on expression */
				aclresult = object_aclcheck(TypeRelationId, exprtypid, GetUserId(), ACL_USAGE);
				if (aclresult != ACLCHECK_OK)
					aclcheck_error_type(aclresult, exprtypid);
				CheckUsageOnTypesInSingleRelExpr(prop->expr, elem->relid, GetUserId());

				/* Rule 3: graph-wide property type & collation consistency */
				foreach_node(PropertyGraphPropInfo, pi, all_props)
				{
					if (strcmp(pi->propname, prop->propname) == 0)
					{
						gprop = pi;
						break;
					}
				}
				if (!gprop)
				{
					gprop = makeNode(PropertyGraphPropInfo);
					gprop->propname = pstrdup(prop->propname);
					gprop->typid = exprtypid;
					gprop->typmod = exprtypmod;
					gprop->collation = exprcoll;
					all_props = lappend(all_props, gprop);
				}
				else
				{
					if (gprop->typid != exprtypid || gprop->typmod != exprtypmod)
						ereport(ERROR,
								errcode(ERRCODE_SYNTAX_ERROR),
								errmsg("property \"%s\" data type mismatch: %s vs. %s",
									   prop->propname,
									   format_type_with_typemod(gprop->typid, gprop->typmod),
									   format_type_with_typemod(exprtypid, exprtypmod)),
								errdetail("In a property graph, a property of the same name has to have the same data type in each label."));

					if (gprop->collation != exprcoll)
						ereport(ERROR,
								errcode(ERRCODE_SYNTAX_ERROR),
								errmsg("property \"%s\" collation mismatch: %s vs. %s",
									   prop->propname,
									   get_collation_name(gprop->collation),
									   get_collation_name(exprcoll)),
								errdetail("In a property graph, a property of the same name has to have the same collation in each label."));
				}
			}

			/* Rule 2: same label name across elements => identical property name set */
			{
				PropertyGraphLabelDef *ref_lbl = NULL;

				foreach_node(PropertyGraphLabelDef, sl, seen_labels)
				{
					if (strcmp(sl->labelname, lbl->labelname) == 0)
					{
						ref_lbl = sl;
						break;
					}
				}
				if (!ref_lbl)
					seen_labels = lappend(seen_labels, lbl);
				else
				{
					if (list_length(lbl->properties) != list_length(ref_lbl->properties))
						ereport(ERROR,
								errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
								errmsg("mismatching number of properties in definition of label \"%s\"",
									   lbl->labelname));

					foreach_node(PropertyGraphPropertyDef, lp, lbl->properties)
					{
						if (propgraph_label_find_property(ref_lbl, lp->propname) == NULL)
							ereport(ERROR,
									errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
									errmsg("mismatching property names in definition of label \"%s\"",
										   lbl->labelname));
					}
				}
			}
		}
	}

	pgdef->properties = all_props;
}

/*
 * Check that userid holds SELECT privilege (table-level or column-level) on
 * every column referenced by a property graph definition, per ISO/IEC 9075-16
 * Clause 11.19 Access Rule 2.
 */
static void
check_rel_cols_select_priv(Oid relid, const List *attnums, Oid userid)
{
	if (pg_class_aclcheck(relid, userid, ACL_SELECT) == ACLCHECK_OK)
		return;

	foreach_int(attnum, attnums)
	{
		if (pg_attribute_aclcheck(relid, attnum, userid, ACL_SELECT) != ACLCHECK_OK)
			aclcheck_error(ACLCHECK_NO_PRIV,
						   get_relkind_objtype(get_rel_relkind(relid)),
						   get_rel_name(relid));
	}
}

static void
check_propgraph_select_privs(const PropertyGraphDef *pgdef, Oid userid)
{
	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		bool		has_table_select =
			(pg_class_aclcheck(elem->relid, userid, ACL_SELECT) == ACLCHECK_OK);

		if (!has_table_select)
		{
			check_rel_cols_select_priv(elem->relid, elem->key_attnums, userid);

			foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
			{
				foreach_node(PropertyGraphPropertyDef, prop, lbl->properties)
				{
					List	   *vars = pull_vars_of_level(prop->expr, 0);

					foreach_node(Var, var, vars)
					{
						if (pg_attribute_aclcheck(elem->relid, var->varattno,
												  userid, ACL_SELECT) != ACLCHECK_OK)
							aclcheck_error(ACLCHECK_NO_PRIV,
										   get_relkind_objtype(get_rel_relkind(elem->relid)),
										   get_rel_name(elem->relid));
					}
					list_free(vars);
				}
			}
		}

		if (elem->kind == PGEKIND_EDGE)
		{
			PropertyGraphElementDef *src = propgraph_find_element(pgdef, elem->src_vertex);
			PropertyGraphElementDef *dst = propgraph_find_element(pgdef, elem->dest_vertex);

			if (!has_table_select)
			{
				check_rel_cols_select_priv(elem->relid, elem->src_key_attnums, userid);
				check_rel_cols_select_priv(elem->relid, elem->dest_key_attnums, userid);
			}
			check_rel_cols_select_priv(src->relid, elem->src_ref_attnums, userid);
			check_rel_cols_select_priv(dst->relid, elem->dest_ref_attnums, userid);
		}
	}
}

/* ================================================================
 * Catalog storage & dependency tracking (pg_propgraph)
 * ================================================================
 */

static Oid
store_propgraph_def(Oid pgrelid, PropertyGraphDef *pgdef, bool is_update)
{
	Relation	rel;
	Datum		values[Natts_pg_propgraph] = {0};
	bool		nulls[Natts_pg_propgraph] = {0};
	char	   *defstr = nodeToString(pgdef);
	Oid			pgdefOid;

	rel = table_open(PropgraphRelationId, RowExclusiveLock);

	if (!is_update)
	{
		HeapTuple	tup;

		pgdefOid = GetNewOidWithIndex(rel, PropgraphOidIndexId, Anum_pg_propgraph_oid);
		values[Anum_pg_propgraph_oid - 1] = ObjectIdGetDatum(pgdefOid);
		values[Anum_pg_propgraph_pgrelid - 1] = ObjectIdGetDatum(pgrelid);
		values[Anum_pg_propgraph_pgdef - 1] = CStringGetTextDatum(defstr);

		tup = heap_form_tuple(RelationGetDescr(rel), values, nulls);
		CatalogTupleInsert(rel, tup);
		heap_freetuple(tup);
	}
	else
	{
		HeapTuple	oldtup;
		HeapTuple	newtup;
		bool		replaces[Natts_pg_propgraph] = {0};

		oldtup = SearchSysCache1(PROPGRAPHRELID, ObjectIdGetDatum(pgrelid));
		if (!HeapTupleIsValid(oldtup))
			elog(ERROR, "cache lookup failed for property graph %u", pgrelid);

		pgdefOid = ((Form_pg_propgraph) GETSTRUCT(oldtup))->oid;
		values[Anum_pg_propgraph_pgdef - 1] = CStringGetTextDatum(defstr);
		replaces[Anum_pg_propgraph_pgdef - 1] = true;

		newtup = heap_modify_tuple(oldtup, RelationGetDescr(rel),
								   values, nulls, replaces);
		CatalogTupleUpdate(rel, &newtup->t_self, newtup);
		heap_freetuple(newtup);
		ReleaseSysCache(oldtup);
	}

	pfree(defstr);
	table_close(rel, RowExclusiveLock);

	return pgdefOid;
}

static void
add_attnum_list_deps(Oid relid, const List *attnums, ObjectAddresses *addrs)
{
	foreach_int(attnum, attnums)
	{
		ObjectAddress referenced;

		ObjectAddressSubSet(referenced, RelationRelationId, relid, attnum);
		add_exact_object_address(&referenced, addrs);
	}
}

static void
add_oid_list_deps(Oid classid, const List *oids, ObjectAddresses *addrs)
{
	foreach_oid(oid, oids)
	{
		ObjectAddress referenced;

		ObjectAddressSet(referenced, classid, oid);
		add_exact_object_address(&referenced, addrs);
	}
}

/*
 * Record pg_depend entries for the serialized PropertyGraphDef, mirroring
 * how pg_rewrite records dependencies for VIEWs:
 *   - DEPENDENCY_INTERNAL from pg_propgraph -> pg_class(pgrelid)
 *   - DEPENDENCY_NORMAL from pg_propgraph -> every element table, key column,
 *     edge equality operator, property type/collation, and property expression.
 */
static void
record_propgraph_dependencies(Oid pgdefOid, Oid pgrelid,
							  const PropertyGraphDef *pgdef)
{
	ObjectAddress myself;
	ObjectAddress referenced;
	ObjectAddresses *addrs;

	ObjectAddressSet(myself, PropgraphRelationId, pgdefOid);
	ObjectAddressSet(referenced, RelationRelationId, pgrelid);
	recordDependencyOn(&myself, &referenced, DEPENDENCY_INTERNAL);

	addrs = new_object_addresses();

	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		ObjectAddressSet(referenced, RelationRelationId, elem->relid);
		add_exact_object_address(&referenced, addrs);

		add_attnum_list_deps(elem->relid, elem->key_attnums, addrs);

		if (elem->kind == PGEKIND_EDGE)
		{
			PropertyGraphElementDef *src = propgraph_find_element(pgdef, elem->src_vertex);
			PropertyGraphElementDef *dst = propgraph_find_element(pgdef, elem->dest_vertex);

			add_attnum_list_deps(elem->relid, elem->src_key_attnums, addrs);
			add_attnum_list_deps(src->relid, elem->src_ref_attnums, addrs);
			add_oid_list_deps(OperatorRelationId, elem->src_eqops, addrs);

			add_attnum_list_deps(elem->relid, elem->dest_key_attnums, addrs);
			add_attnum_list_deps(dst->relid, elem->dest_ref_attnums, addrs);
			add_oid_list_deps(OperatorRelationId, elem->dest_eqops, addrs);
		}

		foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
		{
			foreach_node(PropertyGraphPropertyDef, prop, lbl->properties)
			{
				recordDependencyOnSingleRelExpr(&myself,
												(Node *) copyObject(prop->expr),
												elem->relid,
												DEPENDENCY_NORMAL,
												DEPENDENCY_NORMAL,
												false);
			}
		}
	}

	foreach_node(PropertyGraphPropInfo, pi, pgdef->properties)
	{
		ObjectAddressSet(referenced, TypeRelationId, pi->typid);
		add_exact_object_address(&referenced, addrs);

		if (OidIsValid(pi->collation) && pi->collation != DEFAULT_COLLATION_OID)
		{
			ObjectAddressSet(referenced, CollationRelationId, pi->collation);
			add_exact_object_address(&referenced, addrs);
		}
	}

	record_object_address_dependencies(&myself, addrs, DEPENDENCY_NORMAL);
	free_object_addresses(addrs);
}

/* ================================================================
 * ALTER PROPERTY GRAPH
 * ================================================================
 */

static PropertyGraphElementDef *
find_element_checked(ParseState *pstate, Oid pgrelid,
					 const PropertyGraphDef *pgdef,
					 const char *alias, char expected_kind)
{
	PropertyGraphElementDef *elem = propgraph_find_element(pgdef, alias);

	if (!elem)
		ereport(ERROR,
				errcode(ERRCODE_UNDEFINED_OBJECT),
				errmsg("property graph \"%s\" has no element \"%s\"",
					   get_rel_name(pgrelid), alias),
				parser_errposition(pstate, -1));

	if (elem->kind != expected_kind)
		ereport(ERROR,
				errcode(ERRCODE_WRONG_OBJECT_TYPE),
				errmsg("element \"%s\" of property graph \"%s\" is not a %s",
					   alias, get_rel_name(pgrelid),
					   expected_kind == PGEKIND_VERTEX ? "vertex" : "edge"),
				parser_errposition(pstate, -1));

	return elem;
}

ObjectAddress
AlterPropGraph(ParseState *pstate, const AlterPropGraphStmt *stmt)
{
	Oid			pgrelid;
	Oid			pgdefOid;
	ObjectAddress pgaddress;
	PropertyGraphDef *pgdef;

	pgrelid = RangeVarGetRelidExtended(stmt->pgname,
									   ShareRowExclusiveLock,
									   stmt->missing_ok ? RVR_MISSING_OK : 0,
									   RangeVarCallbackOwnsRelation,
									   NULL);
	if (pgrelid == InvalidOid)
	{
		ereport(NOTICE,
				(errmsg("relation \"%s\" does not exist, skipping",
						stmt->pgname->relname)));
		return InvalidObjectAddress;
	}

	ObjectAddressSet(pgaddress, RelationRelationId, pgrelid);
	pgdef = copyObject(get_propgraph_def(pgrelid));

	foreach_node(PropGraphVertex, vertex, stmt->add_vertex_tables)
	{
		char		pers = RELPERSISTENCE_PERMANENT;
		PropertyGraphElementDef *velem;

		velem = build_vertex_element_def(pstate, vertex, &pers);
		if (pers == RELPERSISTENCE_TEMP && get_rel_persistence(pgrelid) != RELPERSISTENCE_TEMP)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("cannot add temporary element table to non-temporary property graph"),
					 errdetail("Table \"%s\" is a temporary table.", get_rel_name(velem->relid)),
					 parser_errposition(pstate, vertex->vtable->location)));

		if (propgraph_find_element(pgdef, velem->alias) != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("alias \"%s\" already exists in property graph \"%s\"",
							velem->alias, stmt->pgname->relname),
					 parser_errposition(pstate, vertex->vtable->location)));

		pgdef->elements = lappend(pgdef->elements, velem);
	}

	foreach_node(PropGraphEdge, edge, stmt->add_edge_tables)
	{
		char		pers = RELPERSISTENCE_PERMANENT;
		PropertyGraphElementDef *eelem;

		eelem = build_edge_element_def(pstate, edge, pgdef, &pers);
		if (pers == RELPERSISTENCE_TEMP && get_rel_persistence(pgrelid) != RELPERSISTENCE_TEMP)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("cannot add temporary element table to non-temporary property graph"),
					 errdetail("Table \"%s\" is a temporary table.", get_rel_name(eelem->relid)),
					 parser_errposition(pstate, edge->etable->location)));

		if (propgraph_find_element(pgdef, eelem->alias) != NULL)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					 errmsg("alias \"%s\" already exists in property graph \"%s\"",
							eelem->alias, stmt->pgname->relname),
					 parser_errposition(pstate, edge->etable->location)));

		pgdef->elements = lappend(pgdef->elements, eelem);
	}

	foreach_node(String, vname, stmt->drop_vertex_tables)
	{
		char	   *alias = strVal(vname);
		PropertyGraphElementDef *velem;
		List	   *dep_edges = NIL;

		velem = find_element_checked(pstate, pgrelid, pgdef, alias, PGEKIND_VERTEX);

		foreach_node(PropertyGraphElementDef, e, pgdef->elements)
		{
			if (e->kind == PGEKIND_EDGE &&
				(strcmp(e->src_vertex, alias) == 0 ||
				 strcmp(e->dest_vertex, alias) == 0))
				dep_edges = lappend(dep_edges, e);
		}

		if (dep_edges != NIL)
		{
			if (stmt->drop_behavior == DROP_RESTRICT)
			{
				PropertyGraphElementDef *first_edge = linitial_node(PropertyGraphElementDef, dep_edges);

				ereport(ERROR,
						(errcode(ERRCODE_DEPENDENT_OBJECTS_STILL_EXIST),
						 errmsg("cannot drop vertex table \"%s\" because other objects depend on it",
								alias),
						 errdetail("edge table \"%s\" of property graph \"%s\" depends on vertex table \"%s\"",
								   first_edge->alias, get_rel_name(pgrelid), alias),
						 errhint("Use DROP ... CASCADE to drop the dependent objects too.")));
			}
			foreach_node(PropertyGraphElementDef, e, dep_edges)
			{
				ereport(NOTICE,
						(errmsg("drop cascades to edge table \"%s\" of property graph \"%s\"",
								e->alias, get_rel_name(pgrelid))));
				pgdef->elements = list_delete_ptr(pgdef->elements, e);
			}
		}

		pgdef->elements = list_delete_ptr(pgdef->elements, velem);
	}

	foreach_node(String, ename, stmt->drop_edge_tables)
	{
		PropertyGraphElementDef *eelem;

		eelem = find_element_checked(pstate, pgrelid, pgdef, strVal(ename), PGEKIND_EDGE);
		pgdef->elements = list_delete_ptr(pgdef->elements, eelem);
	}

	foreach_node(PropGraphLabelAndProperties, lp, stmt->add_labels)
	{
		char		ekind = (stmt->element_kind == PROPGRAPH_ELEMENT_KIND_VERTEX)
			? PGEKIND_VERTEX : PGEKIND_EDGE;
		PropertyGraphElementDef *elem;
		PropertyGraphLabelDef *ldef;

		Assert(lp->label);
		elem = find_element_checked(pstate, pgrelid, pgdef, stmt->element_alias, ekind);

		if (propgraph_elem_find_label(elem, lp->label) != NULL)
			ereport(ERROR,
					errcode(ERRCODE_DUPLICATE_OBJECT),
					errmsg("element \"%s\" already has label \"%s\"",
						   elem->alias, lp->label));

		ldef = makeNode(PropertyGraphLabelDef);
		ldef->labelname = pstrdup(lp->label);
		ldef->properties = build_element_properties(elem->relid, lp->properties);
		elem->labels = lappend(elem->labels, ldef);
	}

	if (stmt->drop_label)
	{
		char		ekind = (stmt->element_kind == PROPGRAPH_ELEMENT_KIND_VERTEX)
			? PGEKIND_VERTEX : PGEKIND_EDGE;
		PropertyGraphElementDef *elem;
		PropertyGraphLabelDef *ldef;

		elem = find_element_checked(pstate, pgrelid, pgdef, stmt->element_alias, ekind);
		ldef = propgraph_elem_find_label(elem, stmt->drop_label);
		if (!ldef)
			ereport(ERROR,
					errcode(ERRCODE_UNDEFINED_OBJECT),
					errmsg("property graph \"%s\" element \"%s\" has no label \"%s\"",
						   get_rel_name(pgrelid), stmt->element_alias, stmt->drop_label),
					parser_errposition(pstate, -1));

		if (list_length(elem->labels) == 1)
			ereport(ERROR,
					(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
					 errmsg("cannot drop the last label from element \"%s\"",
							stmt->element_alias),
					 errhint("Every element must have at least one label.")));

		elem->labels = list_delete_ptr(elem->labels, ldef);
	}

	if (stmt->add_properties)
	{
		char		ekind = (stmt->element_kind == PROPGRAPH_ELEMENT_KIND_VERTEX)
			? PGEKIND_VERTEX : PGEKIND_EDGE;
		PropertyGraphElementDef *elem;
		PropertyGraphLabelDef *ldef;
		List	   *new_props;

		elem = find_element_checked(pstate, pgrelid, pgdef, stmt->element_alias, ekind);
		ldef = propgraph_elem_find_label(elem, stmt->alter_label);
		if (!ldef)
			ereport(ERROR,
					errcode(ERRCODE_UNDEFINED_OBJECT),
					errmsg("property graph \"%s\" element \"%s\" has no label \"%s\"",
						   get_rel_name(pgrelid), stmt->element_alias, stmt->alter_label),
					parser_errposition(pstate, -1));

		new_props = build_element_properties(elem->relid, stmt->add_properties);
		foreach_node(PropertyGraphPropertyDef, np, new_props)
		{
			if (propgraph_label_find_property(ldef, np->propname) != NULL)
				ereport(ERROR,
						errcode(ERRCODE_DUPLICATE_OBJECT),
						errmsg("property \"%s\" already exists", np->propname));
			ldef->properties = lappend(ldef->properties, np);
		}
	}

	if (stmt->drop_properties)
	{
		char		ekind = (stmt->element_kind == PROPGRAPH_ELEMENT_KIND_VERTEX)
			? PGEKIND_VERTEX : PGEKIND_EDGE;
		PropertyGraphElementDef *elem;
		PropertyGraphLabelDef *ldef;

		elem = find_element_checked(pstate, pgrelid, pgdef, stmt->element_alias, ekind);
		ldef = propgraph_elem_find_label(elem, stmt->alter_label);
		if (!ldef)
			ereport(ERROR,
					errcode(ERRCODE_UNDEFINED_OBJECT),
					errmsg("property graph \"%s\" element \"%s\" has no label \"%s\"",
						   get_rel_name(pgrelid), stmt->element_alias, stmt->alter_label),
					parser_errposition(pstate, -1));

		foreach_node(String, pname, stmt->drop_properties)
		{
			char	   *propname = strVal(pname);
			PropertyGraphPropertyDef *pdef = propgraph_label_find_property(ldef, propname);

			if (!pdef)
				ereport(ERROR,
						errcode(ERRCODE_UNDEFINED_OBJECT),
						errmsg("property graph \"%s\" element \"%s\" label \"%s\" has no property \"%s\"",
							   get_rel_name(pgrelid), stmt->element_alias,
							   stmt->alter_label, propname),
						parser_errposition(pstate, -1));

			ldef->properties = list_delete_ptr(ldef->properties, pdef);
		}
	}

	validate_propgraph_def(pgdef);
	check_propgraph_select_privs(pgdef, GetUserId());

	/*
	 * If labels, properties, or elements were dropped, ensure no dependent
	 * view's GRAPH_TABLE clause references a label or property that no longer
	 * exists in the altered property graph.
	 */
	if (stmt->drop_label || stmt->drop_properties ||
		stmt->drop_vertex_tables || stmt->drop_edge_tables)
	{
		Relation	depRel = table_open(DependRelationId, AccessShareLock);
		ScanKeyData key[2];
		SysScanDesc scan;
		HeapTuple	deptup;

		ScanKeyInit(&key[0], Anum_pg_depend_refclassid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(RelationRelationId));
		ScanKeyInit(&key[1], Anum_pg_depend_refobjid,
					BTEqualStrategyNumber, F_OIDEQ,
					ObjectIdGetDatum(pgrelid));
		scan = systable_beginscan(depRel, DependReferenceIndexId, true, NULL, 2, key);
		while (HeapTupleIsValid(deptup = systable_getnext(scan)))
		{
			Form_pg_depend dep = (Form_pg_depend) GETSTRUCT(deptup);
			Relation	rewRel;
			HeapTuple	rewtup;
			Datum		actDatum;
			bool		isnull;
			Node	   *action;
			Oid			viewOid;

			if (dep->classid != RewriteRelationId)
				continue;

			rewRel = table_open(RewriteRelationId, AccessShareLock);
			rewtup = get_catalog_object_by_oid(rewRel, Anum_pg_rewrite_oid, dep->objid);
			if (!HeapTupleIsValid(rewtup))
			{
				table_close(rewRel, AccessShareLock);
				continue;
			}
			viewOid = ((Form_pg_rewrite) GETSTRUCT(rewtup))->ev_class;
			actDatum = heap_getattr(rewtup, Anum_pg_rewrite_ev_action,
									RelationGetDescr(rewRel), &isnull);
			action = isnull ? NULL : stringToNode(TextDatumGetCString(actDatum));
			table_close(rewRel, AccessShareLock);

			if (action)
			{
				/* Check if any GraphLabelRef or GraphPropertyRef was removed */
				List	   *queries = IsA(action, List) ? (List *) action : list_make1(action);

				foreach_node(Query, q, queries)
				{
					foreach_node(RangeTblEntry, rte, q->rtable)
					{
						if (rte->rtekind != RTE_GRAPH_TABLE || rte->relid != pgrelid)
							continue;

						if (stmt->drop_label && !propgraph_has_label(pgdef, stmt->drop_label))
							ereport(ERROR,
									(errcode(ERRCODE_DEPENDENT_OBJECTS_STILL_EXIST),
									 errmsg("cannot drop label %s of property graph %s because other objects depend on it",
											stmt->drop_label, get_rel_name(pgrelid)),
									 errdetail("view %s depends on property graph %s",
											   get_rel_name(viewOid), get_rel_name(pgrelid))));

						foreach_node(String, pname, stmt->drop_properties)
						{
							if (!propgraph_find_property(pgdef, strVal(pname)))
								ereport(ERROR,
										(errcode(ERRCODE_DEPENDENT_OBJECTS_STILL_EXIST),
										 errmsg("cannot drop property %s of property graph %s because other objects depend on it",
												strVal(pname), get_rel_name(pgrelid)),
										 errdetail("view %s depends on property graph %s",
												   get_rel_name(viewOid), get_rel_name(pgrelid))));
						}
					}
				}
			}
		}
		systable_endscan(scan);
		table_close(depRel, AccessShareLock);
	}

	pgdefOid = store_propgraph_def(pgrelid, pgdef, true);
	deleteDependencyRecordsFor(PropgraphRelationId, pgdefOid, false);
	record_propgraph_dependencies(pgdefOid, pgrelid, pgdef);

	CommandCounterIncrement();

	CacheInvalidateRelcacheByRelid(pgrelid);

	return pgaddress;
}

/* ================================================================
 * SQL introspection SRFs (backing information_schema & psql \d)
 * ================================================================
 */

static ArrayType *
int_list_to_int2_array(const List *list)
{
	int			n = list_length(list);
	Datum	   *datums = palloc_array(Datum, Max(1, n));
	int			i = 0;

	foreach_int(v, list)
		datums[i++] = Int16GetDatum((int16) v);

	return construct_array_builtin(datums, n, INT2OID);
}

Datum
pg_get_propgraph_elements(PG_FUNCTION_ARGS)
{
	Oid			pgrelid = PG_GETARG_OID(0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	PropertyGraphDef *pgdef;

	InitMaterializedSRF(fcinfo, 0);

	if (!SearchSysCacheExists1(PROPGRAPHRELID, ObjectIdGetDatum(pgrelid)))
		return (Datum) 0;

	pgdef = get_propgraph_def(pgrelid);

	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		Datum		values[10] = {0};
		bool		nulls[10] = {0};

		CHECK_FOR_INTERRUPTS();

		values[0] = CStringGetTextDatum(elem->alias);
		values[1] = ObjectIdGetDatum(elem->relid);
		values[2] = CharGetDatum(elem->kind);
		values[3] = PointerGetDatum(int_list_to_int2_array(elem->key_attnums));

		if (elem->kind == PGEKIND_EDGE)
		{
			values[4] = CStringGetTextDatum(elem->src_vertex);
			values[5] = PointerGetDatum(int_list_to_int2_array(elem->src_key_attnums));
			values[6] = PointerGetDatum(int_list_to_int2_array(elem->src_ref_attnums));
			values[7] = CStringGetTextDatum(elem->dest_vertex);
			values[8] = PointerGetDatum(int_list_to_int2_array(elem->dest_key_attnums));
			values[9] = PointerGetDatum(int_list_to_int2_array(elem->dest_ref_attnums));
		}
		else
		{
			nulls[4] = nulls[5] = nulls[6] = true;
			nulls[7] = nulls[8] = nulls[9] = true;
		}

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	return (Datum) 0;
}

Datum
pg_get_propgraph_labels(PG_FUNCTION_ARGS)
{
	Oid			pgrelid = PG_GETARG_OID(0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	PropertyGraphDef *pgdef;

	InitMaterializedSRF(fcinfo, 0);

	if (!SearchSysCacheExists1(PROPGRAPHRELID, ObjectIdGetDatum(pgrelid)))
		return (Datum) 0;

	pgdef = get_propgraph_def(pgrelid);

	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
		{
			Datum		values[2];
			bool		nulls[2] = {false, false};

			CHECK_FOR_INTERRUPTS();

			values[0] = CStringGetTextDatum(elem->alias);
			values[1] = CStringGetTextDatum(lbl->labelname);
			tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
		}
	}

	return (Datum) 0;
}

Datum
pg_get_propgraph_properties(PG_FUNCTION_ARGS)
{
	Oid			pgrelid = PG_GETARG_OID(0);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	PropertyGraphDef *pgdef;

	InitMaterializedSRF(fcinfo, 0);

	if (!SearchSysCacheExists1(PROPGRAPHRELID, ObjectIdGetDatum(pgrelid)))
		return (Datum) 0;

	pgdef = get_propgraph_def(pgrelid);

	foreach_node(PropertyGraphElementDef, elem, pgdef->elements)
	{
		List	   *dpctx = deparse_context_for(get_rel_name(elem->relid), elem->relid);

		foreach_node(PropertyGraphLabelDef, lbl, elem->labels)
		{
			foreach_node(PropertyGraphPropertyDef, prop, lbl->properties)
			{
				Datum		values[7];
				bool		nulls[7] = {0};
				PropertyGraphPropInfo *pinfo = propgraph_find_property(pgdef, prop->propname);
				char	   *exprstr = deparse_expression(prop->expr, dpctx, false, false);

				CHECK_FOR_INTERRUPTS();

				values[0] = CStringGetTextDatum(elem->alias);
				values[1] = CStringGetTextDatum(lbl->labelname);
				values[2] = CStringGetTextDatum(prop->propname);
				values[3] = CStringGetTextDatum(exprstr);
				values[4] = ObjectIdGetDatum(pinfo ? pinfo->typid : exprType(prop->expr));
				values[5] = Int32GetDatum(pinfo ? pinfo->typmod : exprTypmod(prop->expr));
				values[6] = ObjectIdGetDatum(pinfo ? pinfo->collation : exprCollation(prop->expr));

				tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
			}
		}
	}

	return (Datum) 0;
}
