/*-------------------------------------------------------------------------
 *
 * propgraphcmds.h
 *	  prototypes for propgraphcmds.c.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/commands/propgraphcmds.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PROPGRAPHCMDS_H
#define PROPGRAPHCMDS_H

#include "catalog/objectaddress.h"
#include "nodes/parsenodes.h"
#include "parser/parse_node.h"

extern ObjectAddress CreatePropGraph(ParseState *pstate, const CreatePropGraphStmt *stmt);
extern ObjectAddress AlterPropGraph(ParseState *pstate, const AlterPropGraphStmt *stmt);

/* Helpers for reading & inspecting serialized PropertyGraphDef trees */
extern PropertyGraphDef *get_propgraph_def(Oid propgraphid);
extern PropertyGraphElementDef *propgraph_find_element(const PropertyGraphDef *pgdef,
													   const char *alias);
extern PropertyGraphPropInfo *propgraph_find_property(const PropertyGraphDef *pgdef,
													  const char *propname);
extern bool propgraph_has_label(const PropertyGraphDef *pgdef, const char *labelname);
extern PropertyGraphLabelDef *propgraph_elem_find_label(const PropertyGraphElementDef *elem,
														const char *labelname);
extern PropertyGraphPropertyDef *propgraph_label_find_property(const PropertyGraphLabelDef *lbl,
															   const char *propname);
extern bool propgraph_label_has_property(const PropertyGraphDef *pgdef,
										 const char *labelname,
										 const char *propname);
extern Node *propgraph_elem_find_property_expr(const PropertyGraphElementDef *elem,
											   const char *propname);

#endif							/* PROPGRAPHCMDS_H */
